/*
* (C) 2018-2026 see Authors.txt
*
* This file is part of MPC-BE.
*
* MPC-BE is free software; you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation; either version 3 of the License, or
* (at your option) any later version.
*
* MPC-BE is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program.  If not, see <http://www.gnu.org/licenses/>.
*
*/

#include "stdafx.h"
#include <uuids.h>
#include <Mferror.h>
#include <Mfidl.h>
#include <optional>
#include <limits>
#include <algorithm>
#include <vector>
#include <cmath>
#include <cwctype>
#include <fstream>
#include "Helper.h"
#include "Times.h"
#include "resource.h"
#include "VideoRenderer.h"
#include "Version.h"
#include "DX11VideoProcessor.h"
#include <ID3DVideoMemoryConfiguration.h>
#include "Shaders.h"
#include "Utils/CPUInfo.h"

#include <dxgi1_6.h>

#include "../external/minhook/include/MinHook.h"

bool g_bPresent = false;
bool g_bCreateSwapChain = false;
HWND g_hWnd = nullptr;

typedef BOOL(WINAPI* pSetWindowPos)(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags);

pSetWindowPos pOrigSetWindowPosDX11 = nullptr;
static BOOL WINAPI pNewSetWindowPosDX11(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags)
{
	if (g_bPresent && g_hWnd == hWnd) {
		DLog(L"call SetWindowPos() function during Present()");
		uFlags |= SWP_ASYNCWINDOWPOS;
	}
	return pOrigSetWindowPosDX11(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

typedef LONG(WINAPI* pSetWindowLongA)(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong);

pSetWindowLongA pOrigSetWindowLongADX11 = nullptr;
static LONG WINAPI pNewSetWindowLongADX11(
	_In_ HWND hWnd,
	_In_ int nIndex,
	_In_ LONG dwNewLong)
{
	if (g_bCreateSwapChain && g_hWnd == hWnd) {
		DLog(L"Blocking call SetWindowLongA() function during create fullscreen swap chain");
		return 0L;
	}
	return pOrigSetWindowLongADX11(hWnd, nIndex, dwNewLong);
}

template <typename T>
inline bool HookFunc(T** ppSystemFunction, PVOID pHookFunction)
{
	return MH_CreateHook(*ppSystemFunction, pHookFunction, reinterpret_cast<LPVOID*>(ppSystemFunction)) == MH_OK;
}

static const ScalingShaderResId s_Upscaling11ResIDs[UPSCALE_COUNT] = {
	{0,                            0,                            L"Nearest-neighbor"  },
	{IDF_PS_11_INTERP_MITCHELL4_X, IDF_PS_11_INTERP_MITCHELL4_Y, L"Mitchell-Netravali"},
	{IDF_PS_11_INTERP_CATMULL4_X,  IDF_PS_11_INTERP_CATMULL4_Y,  L"Catmull-Rom"       },
	{IDF_PS_11_INTERP_LANCZOS2_X,  IDF_PS_11_INTERP_LANCZOS2_Y,  L"Lanczos2"          },
	{IDF_PS_11_INTERP_LANCZOS3_X,  IDF_PS_11_INTERP_LANCZOS3_Y,  L"Lanczos3"          },
	{IDF_PS_11_INTERP_JINC2,       IDF_PS_11_INTERP_JINC2,       L"Jinc2m"            },
	{IDF_PS_11_INTERP_EWAJINC3,    IDF_PS_11_INTERP_EWAJINC3,    L"EWA Jinc3"         },
	{IDF_PS_11_INTERP_EWAJINC3,    IDF_PS_11_INTERP_EWAJINC3,    L"EWA Jinc3 Sharp"   },
	{IDF_PS_11_INTERP_RAVU_ZOOM_AR_R3, IDF_PS_11_INTERP_RAVU_ZOOM_AR_R3, L"RAVU-Zoom-AR-r3" },
};

static const ScalingShaderResId s_Downscaling11ResIDs[DOWNSCALE_COUNT] = {
	{IDF_PS_11_CONVOL_BOX_X,       IDF_PS_11_CONVOL_BOX_Y,       L"Box"          },
	{IDF_PS_11_CONVOL_BILINEAR_X,  IDF_PS_11_CONVOL_BILINEAR_Y,  L"Bilinear"     },
	{IDF_PS_11_CONVOL_HAMMING_X,   IDF_PS_11_CONVOL_HAMMING_Y,   L"Hamming"      },
	{IDF_PS_11_CONVOL_BICUBIC05_X, IDF_PS_11_CONVOL_BICUBIC05_Y, L"Bicubic"      },
	{IDF_PS_11_CONVOL_BICUBIC15_X, IDF_PS_11_CONVOL_BICUBIC15_Y, L"Bicubic sharp"},
	{IDF_PS_11_CONVOL_LANCZOS_X,   IDF_PS_11_CONVOL_LANCZOS_Y,   L"Lanczos"      }
};

const UINT dither_size = 32;

struct VERTEX {
	DirectX::XMFLOAT3 Pos;
	DirectX::XMFLOAT2 TexCoord;
};

// must match cbuffer PS_DEBAND in ps_deband.hlsl (16-byte packed)
struct PS_DEBAND_CONSTANTS {
	float clampRect[4];   // min x, min y, max x, max y (pixels, inclusive)
	float threshold;
	float radius;
	float grain;
	uint32_t seed;
	int32_t iterations;
	float thresholdChroma;
	float maxDiffScale;
	float midDiffScale;
};
static_assert(sizeof(PS_DEBAND_CONSTANTS) % 16 == 0);

struct PS_FADE_CONSTANTS {
	float cell[4];  // x0, y0, cell width, cell height (source pixels)
	float limit[4]; // last pixel x, y (inclusive)
};

struct PS_EXTSHADER_CONSTANTS {
	DirectX::XMFLOAT2 pxy; // pixel size in normalized coordinates
	DirectX::XMFLOAT2 wh;  // width and height of texture
	uint32_t counter;      // rendered frame counter
	float clock;           // some time in seconds
	float reserved1;
	float reserved2;
};

static_assert(sizeof(PS_EXTSHADER_CONSTANTS) % 16 == 0);

static void FillVertices(VERTEX (&Vertices)[4], const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	const float src_dx = 1.0f / srcW;
	const float src_dy = 1.0f / srcH;
	float src_l = src_dx * srcRect.left;
	float src_r = src_dx * srcRect.right;
	const float src_t = src_dy * srcRect.top;
	const float src_b = src_dy * srcRect.bottom;

	POINT points[4];
	switch (iRotation) {
	case 90:
		points[0] = { -1, +1 };
		points[1] = { +1, +1 };
		points[2] = { -1, -1 };
		points[3] = { +1, -1 };
		break;
	case 180:
		points[0] = { +1, +1 };
		points[1] = { +1, -1 };
		points[2] = { -1, +1 };
		points[3] = { -1, -1 };
		break;
	case 270:
		points[0] = { +1, -1 };
		points[1] = { -1, -1 };
		points[2] = { +1, +1 };
		points[3] = { -1, +1 };
		break;
	default:
		points[0] = { -1, -1 };
		points[1] = { -1, +1 };
		points[2] = { +1, -1 };
		points[3] = { +1, +1 };
	}

	if (bFlip) {
		std::swap(src_l, src_r);
	}

	// Vertices for drawing whole texture
	// 2 ___4
	//  |\ |
	// 1|_\|3
	Vertices[0] = { {(float)points[0].x, (float)points[0].y, 0}, {src_l, src_b} };
	Vertices[1] = { {(float)points[1].x, (float)points[1].y, 0}, {src_l, src_t} };
	Vertices[2] = { {(float)points[2].x, (float)points[2].y, 0}, {src_r, src_b} };
	Vertices[3] = { {(float)points[3].x, (float)points[3].y, 0}, {src_r, src_t} };
}

static HRESULT CreateVertexBuffer(ID3D11Device* pDevice, ID3D11Buffer** ppVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(ppVertexBuffer);
	ASSERT(*ppVertexBuffer == nullptr);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_BUFFER_DESC BufferDesc = { sizeof(Vertices), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
	D3D11_SUBRESOURCE_DATA InitData = { Vertices, 0, 0 };

	HRESULT hr = pDevice->CreateBuffer(&BufferDesc, &InitData, ppVertexBuffer);
	DLogIf(FAILED(hr), L"CreateVertexBuffer() : CreateBuffer() failed with error {}", HR2Str(hr));

	return hr;
}

static HRESULT FillVertexBuffer(ID3D11DeviceContext* pDeviceContext, ID3D11Buffer* pVertexBuffer,
	const UINT srcW, const UINT srcH, const RECT& srcRect,
	const int iRotation, const bool bFlip)
{
	ASSERT(pVertexBuffer);

	VERTEX Vertices[4];
	FillVertices(Vertices, srcW, srcH, srcRect, iRotation, bFlip);

	D3D11_MAPPED_SUBRESOURCE mr;
	HRESULT hr = pDeviceContext->Map(pVertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"FillVertexBuffer() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &Vertices, sizeof(Vertices));
	pDeviceContext->Unmap(pVertexBuffer, 0);

	return hr;
}

static void TextureBlt11(
	ID3D11DeviceContext* pDeviceContext,
	ID3D11RenderTargetView* pRenderTargetView, D3D11_VIEWPORT& viewport,
	ID3D11InputLayout* pInputLayout,
	ID3D11VertexShader* pVertexShader,
	ID3D11PixelShader* pPixelShader,
	ID3D11ShaderResourceView* pShaderResourceViews,
	ID3D11SamplerState* pSampler,
	ID3D11Buffer* pConstantBuffer,
	ID3D11Buffer* pVertexBuffer)
{
	ASSERT(pDeviceContext);
	ASSERT(pRenderTargetView);
	ASSERT(pShaderResourceViews);

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	pDeviceContext->IASetInputLayout(pInputLayout);
	pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
	pDeviceContext->RSSetViewports(1, &viewport);
	pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	pDeviceContext->VSSetShader(pVertexShader, nullptr, 0);
	pDeviceContext->PSSetShader(pPixelShader, nullptr, 0);
	pDeviceContext->PSSetShaderResources(0, 1, &pShaderResourceViews);
	pDeviceContext->PSSetSamplers(0, 1, &pSampler);
	pDeviceContext->PSSetConstantBuffers(0, 1, &pConstantBuffer);
	pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[1] = {};
	pDeviceContext->PSSetShaderResources(0, 1, views);
}

//
// CDX11VideoProcessor
//

HRESULT CDX11VideoProcessor::AlphaBlt(
	ID3D11ShaderResourceView* pShaderResource,
	ID3D11Texture2D* pRenderTarget,
	ID3D11Buffer* pVertexBuffer,
	D3D11_VIEWPORT* pViewPort,
	ID3D11SamplerState* pSampler)
{
	ID3D11RenderTargetView* pRenderTargetView;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);

	if (S_OK == hr) {
		UINT Stride = sizeof(VERTEX);
		UINT Offset = 0;

		// Set resources
		m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
		m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
		m_pDeviceContext->RSSetViewports(1, pViewPort);
		m_pDeviceContext->OMSetBlendState(m_pAlphaBlendState, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
		m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
		m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
		m_pDeviceContext->PSSetShaderResources(0, 1, &pShaderResource);
		m_pDeviceContext->PSSetSamplers(0, 1, &pSampler);
		m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		m_pDeviceContext->IASetVertexBuffers(0, 1, &pVertexBuffer, &Stride, &Offset);

		// Draw textured quad onto render target
		m_pDeviceContext->Draw(4, 0);

		pRenderTargetView->Release();
	}
	DLogIf(FAILED(hr), L"AlphaBlt() : CreateRenderTargetView() failed with error {}", HR2Str(hr));

	return hr;
}

HRESULT CDX11VideoProcessor::TextureCopyRect(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& destRect,
	ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
	const int iRotation, const bool bFlip)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"TextureCopyRect() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)destRect.left;
	VP.TopLeftY = (FLOAT)destRect.top;
	VP.Width    = (FLOAT)destRect.Width();
	VP.Height   = (FLOAT)destRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, m_pSamplerPoint, pConstantBuffer, m_pVertexBuffer);

	return hr;
}

HRESULT CDX11VideoProcessor::TextureResizeShader(
	const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
	const CRect& srcRect, const CRect& dstRect,
	ID3D11PixelShader* pPixelShader,
	const int iRotation, const bool bFlip, const bool isDownscale)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, iRotation, bFlip);
	if (FAILED(hr)) {
		return hr;
	}

	const PS_RESIZE_CONSTANTS constants = {
		{ (float)Tex.desc.Width, (float)Tex.desc.Height },
		{ 1.0f / Tex.desc.Width, 1.0f / Tex.desc.Height },
		{ (float)srcRect.Width() / dstRect.Width(), (float)srcRect.Height() / dstRect.Height() },
		(EffectiveAntiRinging() || GetScaleSpace(isDownscale) != 0.0f) ? ANTI_RINGING_STRENGTH : 0.0f, // linear and sigmoid scaling ring badly without it
		GetScaleSpace(isDownscale)
	};

	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pResizeShaderConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::TextureResizeShader() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pResizeShaderConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width = (FLOAT)dstRect.Width();
	VP.Height = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	const bool useUpscaleLuts = (pPixelShader == m_pShaderUpscaleX.p) && (m_uActiveUpscaleLutCount > 0);
	if (useUpscaleLuts) {
		ID3D11SamplerState* samplers[MAX_UPSCALE_LUTS] = {};
		for (UINT i = 0; i < m_uActiveUpscaleLutCount; i++) {
			samplers[i] = m_bActiveUpscaleLutNearest[i] ? m_pSamplerPoint.p : m_pSamplerLinearClamp.p;
		}
		m_pDeviceContext->PSSetShaderResources(1, m_uActiveUpscaleLutCount, m_pActiveUpscaleLutSRVs);
		m_pDeviceContext->PSSetSamplers(1, m_uActiveUpscaleLutCount, samplers);
	}

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, pPixelShader, Tex.pShaderResource, m_pSamplerPoint, m_pResizeShaderConstantBuffer, m_pVertexBuffer);

	if (useUpscaleLuts) {
		ID3D11ShaderResourceView* nullSRVs[MAX_UPSCALE_LUTS] = {};
		m_pDeviceContext->PSSetShaderResources(1, m_uActiveUpscaleLutCount, nullSRVs);
	}

	return hr;
}

// CDX11VideoProcessor

CDX11VideoProcessor::CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr)
	: CVideoProcessor(pFilter)
{
	m_bShowStats           = config.bShowStats;
	m_iResizeStats         = config.iResizeStats;
	m_iTexFormat           = config.iTexFormat;
	m_VPFormats            = config.VPFmts;
	m_iVPDeinterlacing     = config.iVPDeinterlacing;
	m_bDeintDouble         = config.bDeintDouble;
	m_bVPScaling           = config.bVPScaling;
	m_iVPSuperRes          = config.iVPSuperRes;
	m_bVPRTXVideoHDR       = config.bVPRTXVideoHDR;
	m_iChromaScaling       = config.iChromaScaling;
	m_iSaturationMode      = config.iSaturationMode;
	m_iDebandStrength      = config.iDebandStrength;
	m_iDebandFadeStrength  = config.iDebandFadeStrength;
	m_iUpscaling           = config.iUpscaling;
	m_iDownscaling         = config.iDownscaling;
	m_bInterpolateAt50pct  = config.bInterpolateAt50pct;
	m_bAntiRinging         = config.bAntiRinging;
	m_bLinearDownscale     = config.bLinearDownscale;
	m_bSigmoidalUpscale    = config.bSigmoidalUpscale;
	m_bAutoProfile         = config.bAutoProfile;
	m_bAutoProfileBt1886   = config.bAutoProfileBt1886;
	m_fFilmGrainStrength   = config.fFilmGrainStrength;
	m_fAbSplitX            = config.fAbSplitX;
	m_fCasSharpness        = config.fCasSharpness;
	m_sLut3DPath           = config.sLut3DPath;
	m_bUseDither           = config.bUseDither;
	m_bDeintBlend          = config.bDeintBlend;
	m_iSwapEffect          = config.iSwapEffect;
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bHdrPreferDoVi       = config.bHdrPreferDoVi;
	m_bHdrPassthrough      = config.bHdrPassthrough;
	m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
	m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;
	m_bHdrLocalMeasurePeak = config.bHdrLocalMeasurePeak;
	m_iHdrDoviToneMappingType = config.iHdrDoviToneMappingType;
	m_iHdrDisplayMaxNits   = config.iHdrDisplayMaxNits;
	m_iHdrToggleDisplay    = config.iHdrToggleDisplay;
	m_iHdrOsdBrightness    = config.iHdrOsdBrightness;
	m_bConvertToSdr        = config.bConvertToSdr;
	m_bSdrToneMapping      = config.iSdrToneMappingType != SDRTM_Fixed;
	m_bSdrMeasurePeak      = config.iSdrToneMappingType == SDRTM_Measured;
	m_iSdrPeakWindowMs     = config.iSdrPeakWindowMs;
	m_iSdrPeakFloorNits    = config.iSdrPeakFloorNits;
	m_bSdrPeakSceneCuts    = config.bSdrPeakSceneCuts;
	m_iSDRDisplayNits      = config.iSDRDisplayNits;

	m_nCurrentAdapter = -1;

	hr = CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&m_pDXGIFactory1);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::CDX11VideoProcessor() : CreateDXGIFactory1() failed with error {}", HR2Str(hr));
		return;
	}

	// set default ProcAmp ranges and values
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);
	SetDefaultDXVA2ProcAmpValues(m_DXVA2ProcAmpValues);

	pOrigSetWindowPosDX11 = SetWindowPos;
	auto ret = HookFunc(&pOrigSetWindowPosDX11, pNewSetWindowPosDX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowPos() fail");

	pOrigSetWindowLongADX11 = SetWindowLongA;
	ret = HookFunc(&pOrigSetWindowLongADX11, pNewSetWindowLongADX11);
	DLogIf(!ret, L"CDX11VideoProcessor::CDX11VideoProcessor() : hook for SetWindowLongA() fail");

	MH_EnableHook(MH_ALL_HOOKS);

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	for (UINT adapter = 0; m_pDXGIFactory1->EnumAdapters(adapter, &pDXGIAdapter) != DXGI_ERROR_NOT_FOUND; ++adapter) {
		CComPtr<IDXGIOutput> pDXGIOutput;
		for (UINT output = 0; pDXGIAdapter->EnumOutputs(output, &pDXGIOutput) != DXGI_ERROR_NOT_FOUND; ++output) {
			DXGI_OUTPUT_DESC desc{};
			if (SUCCEEDED(pDXGIOutput->GetDesc(&desc))) {
				DisplayConfig_t displayConfig = {};
				if (GetDisplayConfig(desc.DeviceName, displayConfig)) {
					m_hdrModeStartState[desc.DeviceName] = displayConfig.HDREnabled();
				}
			}

			pDXGIOutput.Release();
		}

		pDXGIAdapter.Release();
	}
}

CDX11VideoProcessor::~CDX11VideoProcessor()
{
	for (const auto& [displayName, state] : m_hdrModeSavedState) {
		DisplayConfig_t displayConfig = {};
		if (GetDisplayConfig(displayName.c_str(), displayConfig)) {
			if (displayConfig.HDRSupported() && displayConfig.HDREnabled() != state) {
				const auto ret = ToggleHDR(displayConfig, state);
				DLogIf(!ret, L"CDX11VideoProcessor::~CDX11VideoProcessor() : Toggle HDR {} for '{}' failed", state ? L"ON" : L"OFF", displayName);
			}
		}
	}

	m_pFilter->m_pSubPicQueue.Release();
	m_pSubPicAllocator.Release();

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();

	ReleaseDevice();

	m_pDXGIFactory1.Release();

	MH_RemoveHook(SetWindowPos);
	MH_RemoveHook(SetWindowLongA);
}

void CDX11VideoProcessor::QueryDisplayOutputDesc1(const bool bHdrOutput, const bool updateMaxDisplayLum)
{
	if (!m_pDXGIFactory1) {
		return;
	}
	const HMONITOR hMonitor = MonitorFromWindow(m_hWnd, m_hWnd ? MONITOR_DEFAULTTONEAREST : MONITOR_DEFAULTTOPRIMARY);
	CComPtr<IDXGIAdapter1> pDXGIAdapter;
	for (UINT i = 0; m_pDXGIFactory1->EnumAdapters1(i, &pDXGIAdapter) != DXGI_ERROR_NOT_FOUND; ++i) {
		CComPtr<IDXGIOutput> pDXGIOutput;
		for (UINT j = 0; pDXGIAdapter->EnumOutputs(j, &pDXGIOutput) != DXGI_ERROR_NOT_FOUND; ++j) {
			DXGI_OUTPUT_DESC desc;
			if (SUCCEEDED(pDXGIOutput->GetDesc(&desc)) && desc.Monitor == hMonitor) {
				CComPtr<IDXGIOutput6> pDXGIOutput6;
				if (SUCCEEDED(pDXGIOutput->QueryInterface(IID_PPV_ARGS(&pDXGIOutput6)))) {
					DXGI_OUTPUT_DESC1 desc1Out;
					if (SUCCEEDED(pDXGIOutput6->GetDesc1(&desc1Out))) {
						m_DisplayProfile.hdrEnabled = m_bHdrDisplayModeEnabled;
						m_DisplayProfile.acmEnabled = m_bACMEnabled;
						m_DisplayProfile.hasLuminanceRange = desc1Out.MaxLuminance > 0.0f
							&& std::isfinite(desc1Out.MinLuminance)
							&& desc1Out.MinLuminance >= 0.0f
							&& desc1Out.MinLuminance < desc1Out.MaxLuminance;
						m_DisplayProfile.bitsPerColor = static_cast<int>(desc1Out.BitsPerColor);
						m_DisplayProfile.minLuminanceNits = desc1Out.MinLuminance;
						m_DisplayProfile.maxLuminanceNits = m_bHdrDisplayModeEnabled
							? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxLuminance)
							: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxLuminance > 0.0f ? desc1Out.MaxLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);
						m_DisplayProfile.maxFullFrameNits = m_bHdrDisplayModeEnabled
							? AutoProfile::SanitizeHdrMaxNits(desc1Out.MaxFullFrameLuminance)
							: AutoProfile::SanitizeFiniteClamp(desc1Out.MaxFullFrameLuminance > 0.0f ? desc1Out.MaxFullFrameLuminance : 300.0f, 300.0f, 80.0f, 1000.0f);
						m_DisplayProfile.primaries = {
							desc1Out.RedPrimary[0], desc1Out.RedPrimary[1],
							desc1Out.GreenPrimary[0], desc1Out.GreenPrimary[1],
							desc1Out.BluePrimary[0], desc1Out.BluePrimary[1],
							desc1Out.WhitePoint[0], desc1Out.WhitePoint[1]
						};
						if (updateMaxDisplayLum) {
							if (bHdrOutput) {
								auto MaxLuminance = static_cast<UINT>(m_DisplayProfile.maxLuminanceNits);
								if (MaxLuminance != m_MaxDisplayLuminance) {
									m_MaxDisplayLuminance = MaxLuminance;
									m_pFilter->UpdateDisplayInfo();
								}
							} else if (m_MaxDisplayLuminance != 0) {
								m_MaxDisplayLuminance = 0;
								m_pFilter->UpdateDisplayInfo();
							}
						}
					}
				}
				return;
			}
			pDXGIOutput.Release();
		}
		pDXGIAdapter.Release();
	}
}

void CDX11VideoProcessor::FillDisplayParams()
{
	m_bHdrPassthroughSupport = false;
	m_bHdrDisplayModeEnabled = false;
	m_DisplayBitsPerChannel = 8;

	m_bACMEnabled = false;

	MONITORINFOEXW mi = { sizeof(mi) };
	GetMonitorInfoW(MonitorFromWindow(m_hWnd, m_hWnd ? MONITOR_DEFAULTTONEAREST : MONITOR_DEFAULTTOPRIMARY), reinterpret_cast<LPMONITORINFO>(&mi));
	DisplayConfig_t displayConfig = {};

	if (GetDisplayConfig(mi.szDevice, displayConfig)) {
		m_bHdrDisplayModeEnabled = displayConfig.HDREnabled();
		m_bHdrPassthroughSupport = displayConfig.HDRSupported() && m_bHdrDisplayModeEnabled;
		m_DisplayBitsPerChannel = displayConfig.bitsPerChannel;

		m_bACMEnabled = !m_bHdrDisplayModeEnabled && displayConfig.ACMEnabled();
		m_DisplayProfile.hdrEnabled = m_bHdrDisplayModeEnabled;
		m_DisplayProfile.acmEnabled = m_bACMEnabled;
		m_DisplayProfile.sdrWhiteNits = displayConfig.sdrWhiteNits > 0.0f ? displayConfig.sdrWhiteNits : 80.0f;
		m_DisplayProfile.hasValidIcc = false;
		m_sDisplayIccPath = displayConfig.sdrColorProfilePath;
		m_DisplayProfile.iccHasMhc2Conflict = false;
		if (!m_bHdrDisplayModeEnabled && !m_bACMEnabled && !displayConfig.sdrColorProfilePath.empty()) {
			std::ifstream f(displayConfig.sdrColorProfilePath, std::ios::binary | std::ios::ate);
			if (f) {
				const auto size = f.tellg();
				if (size >= 132 && size <= 16 * 1024 * 1024) {
					std::vector<uint8_t> buf(static_cast<size_t>(size));
					f.seekg(0, std::ios::beg);
					if (f.read(reinterpret_cast<char*>(buf.data()), size)
							&& buf[36] == 'a' && buf[37] == 'c' && buf[38] == 's' && buf[39] == 'p') {
						m_DisplayProfile.hasValidIcc = true;
						m_DisplayProfile.iccHasMhc2Conflict = Lut3D::IccBufferHasMhc2Tag(buf.data(), buf.size());
					}
				}
			}
		}
		QueryDisplayOutputDesc1(false, false);
		UpdateAutoProfile();

#ifdef _DEBUG
		auto displayDesc = std::format(L"\nDisplay: {} {}", mi.szDevice, DisplayConfigToString(displayConfig));
		if (displayConfig.bitsPerChannel) {
			auto colenc = ColorEncodingToString(displayConfig.colorEncoding);
			if (colenc) {
				displayDesc.append(std::format(L"\n  Color: {} {}-bit", colenc, displayConfig.bitsPerChannel));
				if (displayConfig.HDRSupported()) {
					displayDesc.append(L", HDR10: ");
					displayDesc.append(displayConfig.HDREnabled() ? L"on" : L"off");

					if (IsWindows11_24H2OrGreater()) {
						auto ColorModeToStr = [](DISPLAYCONFIG_ADVANCED_COLOR_MODE ColorMode) {
							std::wstring str;
#define UNPACK_VALUE(VALUE) case VALUE: str = L"" #VALUE; break;
							switch (ColorMode) {
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG);
								UNPACK_VALUE(DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR);
								default:
									str = std::to_wstring(static_cast<int>(ColorMode));
							};
#undef UNPACK_VALUE

							return str;
						};

						const auto& colors = displayConfig.windows1124H2Colors;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Active: {}, Limited by OS policy: {}, HDR is supported: {}",
													   colors.advancedColorSupported, colors.advancedColorActive,
													   colors.advancedColorLimitedByPolicy, colors.highDynamicRangeSupported));
						displayDesc.append(std::format(L"\n                         HDR enabled: {}, Wide supported: {}, Wide enabled: {}",
													   colors.highDynamicRangeUserEnabled, colors.wideColorSupported,
													   colors.wideColorUserEnabled));
						displayDesc.append(std::format(L"\n                         Display color mode: {}", ColorModeToStr(colors.activeColorMode)));
					} else {
						const auto& colors = displayConfig.advancedColor;
						displayDesc.append(std::format(L"\n         Advanced Color: Supported: {}, Enabled: {}, Wide forced: {}, Force disabled: {}",
													   colors.advancedColorSupported, colors.advancedColorEnabled,
													   colors.wideColorEnforced, colors.advancedColorForceDisabled));
					}
				}
			}
		}

		DLog(L"CDX11VideoProcessor::FillDisplayParams():{}", displayDesc);
#endif
	}
}

HRESULT CDX11VideoProcessor::Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice/* = nullptr*/)
{
	DLog(L"CDX11VideoProcessor::Init()");

	const bool bWindowChanged = displayHdrChanged || (m_hWnd != hwnd);
	g_hWnd = m_hWnd = hwnd;

	FillDisplayParams();

	if (m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen) {
		m_srcVideoTransferFunction = 0;
	}

	if (!m_pDXGIFactory1->IsCurrent()) {
		m_pDXGIFactory1.Release();

		auto hr = CreateDXGIFactory1(IID_IDXGIFactory1, (void**)&m_pDXGIFactory1);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::Init() : CreateDXGIFactory1() failed with error {}", HR2Str(hr));
			return E_FAIL;
		}
	}

	IDXGIAdapter* pDXGIAdapter = nullptr;
	const UINT currentAdapter = GetAdapter(hwnd, m_pDXGIFactory1, &pDXGIAdapter);
	CheckPointer(pDXGIAdapter, E_FAIL);
	if (m_nCurrentAdapter == currentAdapter) {
		SAFE_RELEASE(pDXGIAdapter);

		SetCallbackDevice();

		if (m_hWnd &&
				(!m_pDXGISwapChain1 || m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen || bWindowChanged)) {
			const DXGI_FORMAT prevInternalFmt = m_InternalTexFmt;
			if (m_srcParams.cformat != CF_NONE) {
				UpdateTexParams(m_srcParams.CDepth);
			}
			InitSwapChain(bWindowChanged);
			if (m_srcParams.cformat != CF_NONE) {
				if (m_D3D11VP.IsReady() && m_InternalTexFmt != prevInternalFmt) {
					EXECUTE_ASSERT(S_OK == InitializeD3D11VP(m_srcParams, m_srcWidth, m_srcHeight, &m_pFilter->m_inputMT));
				}
				UpdateTexures();
				SyncSuperRes();
			}
			UpdatePostScaleTexures();
			UpdateStatsStatic();
			m_pFilter->OnDisplayModeChange();
		}

		return S_OK;
	}
	m_nCurrentAdapter = currentAdapter;

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	D3D_FEATURE_LEVEL featureLevels[] = {
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
	};
	D3D_FEATURE_LEVEL featurelevel;

	ID3D11Device *pDevice = nullptr;

	HRESULT hr = D3D11CreateDevice(
		pDXGIAdapter,
		D3D_DRIVER_TYPE_UNKNOWN,
		nullptr,
#ifdef _DEBUG
		D3D11_CREATE_DEVICE_DEBUG,
#else
		0,
#endif
		featureLevels,
		std::size(featureLevels),
		D3D11_SDK_VERSION,
		&pDevice,
		&featurelevel,
		nullptr);
#ifdef _DEBUG
	if (hr == DXGI_ERROR_SDK_COMPONENT_MISSING || (hr == E_FAIL && !IsWindows8OrGreater())) {
		DLog(L"WARNING: D3D11 debugging messages will not be displayed");
		hr = D3D11CreateDevice(
			pDXGIAdapter,
			D3D_DRIVER_TYPE_UNKNOWN,
			nullptr,
			0,
			featureLevels,
			std::size(featureLevels),
			D3D11_SDK_VERSION,
			&pDevice,
			&featurelevel,
			nullptr);
	}
#endif
	SAFE_RELEASE(pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() failed with error {}", HR2Str(hr));
		return hr;
	}

	DLog(L"CDX11VideoProcessor::Init() : D3D11CreateDevice() successfully with feature level {}.{}", (featurelevel >> 12), (featurelevel >> 8) & 0xF);

	hr = SetDevice(pDevice, nullptr);
	pDevice->Release();

	if (S_OK == hr) {
		if (pChangeDevice) {
			*pChangeDevice = true;
		}
	}

	if (m_VendorId == PCIV_INTEL && CPUInfo::HaveSSE41()) {
		m_pCopyGpuFn = CopyGpuFrame_SSE41;
	} else {
		m_pCopyGpuFn = CopyPlaneAsIs;
	}

	return hr;
}

bool CDX11VideoProcessor::Initialized() const
{
	return (m_pDevice.p != nullptr && m_pDeviceContext.p != nullptr);
}

void CDX11VideoProcessor::ReleaseVP()
{
	DLog(L"CDX11VideoProcessor::ReleaseVP()");

	m_pFilter->ResetStreamingTimes2();
	m_RenderStats.Reset();

	if (m_pDeviceContext) {
		m_pDeviceContext->ClearState();
	}

	m_TexSrcVideo.Release();
	m_TexConvertOutput.Release();
	m_TexResize.Release();
	m_TexDeband.Release();
	m_TexAbOriginal.Release();
	m_TexFadeSmall.Release();
	for (auto& tex : m_pFadeStaging) {
		tex.Release();
	}
	ResetFadeDetection();
	ReleaseDebandTimer();
	m_TexsPostScale.Release();

	m_PSConvColorData.Release();
	m_pDoviCurvesConstantBuffer.Release();

	m_D3D11VP.ReleaseVideoProcessor();
	m_iAppliedSuperRes = -1;
	m_strCorrection = nullptr;

	m_srcParams      = {};
	m_srcDXGIFormat  = DXGI_FORMAT_UNKNOWN;
	m_pCopyPlaneFn   = CopyPlaneAsIs;
	m_srcWidth       = 0;
	m_srcHeight      = 0;
}

void CDX11VideoProcessor::ReleaseDevice()
{
	DLog(L"CDX11VideoProcessor::ReleaseDevice()");

	ReleaseVP();
	m_D3D11VP.ReleaseVideoDevice();

	m_StatsBackground.InvalidateDeviceObjects();
	m_Font3D.InvalidateDeviceObjects();
	m_Rect3D.InvalidateDeviceObjects();

	m_Underlay.InvalidateDeviceObjects();
	m_Lines.InvalidateDeviceObjects();
	m_SyncLine.InvalidateDeviceObjects();

	m_TexDither.Release();
	m_bAlphaBitmapEnable = false;
	m_pAlphaBitmapVertex.Release();
	m_TexAlphaBitmap.Release();

	ClearPreScaleShaders();
	ClearPostScaleShaders();
	m_pPSCorrection.Release();
	ReleaseHdrMeasure();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();

	m_pPSHDR10ToneMapping.Release();

	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();
	m_strShaderX = nullptr;
	m_strShaderY = nullptr;
	m_pPSFinalPass.Release();

	m_pCorrectionConstants.Release();
	m_pPostScaleConstants.Release();

	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();

#if TEST_SHADER
	m_pPS_TEST.Release();
#endif

	m_pVSimpleInputLayout.Release();
	m_pVS_Simple.Release();
	m_pPS_Simple.Release();
	m_pPSDeband.Release();
	m_pDebandConstants.Release();
	m_pPSFadeDown.Release();
	m_pFadeConstants.Release();
	m_pPS_BitmapToFrame.Release();
	m_pSamplerPoint.Release();
	m_pSamplerLinear.Release();
	m_pSamplerLinearClamp.Release();
	m_pSamplerDither.Release();
	m_pAlphaBlendState.Release();

	m_Alignment.texture.Release();
	m_Alignment.cformat = {};
	m_Alignment.cx = {};

	m_pVertexBuffer.Release();
	m_pResizeShaderConstantBuffer.Release();
	m_pHalfOUtoInterlaceConstantBuffer.Release();
	m_pFinalPassConstantBuffer.Release();
	ReleaseEwaJinc3Luts();
	ReleaseRavuZoomLut();
	ReleaseLut3D();
	m_pDisplayLutSRV.Release();
	m_pDisplayLut.Release();
	m_sDisplayLutKey.clear();
	m_strDisplayLut = nullptr;

	if (m_pDeviceContext) {
		// need ClearState() (see ReleaseVP()) and Flush() for ID3D11DeviceContext when using DXGI_SWAP_EFFECT_DISCARD in Windows 8/8.1
		m_pDeviceContext->Flush();
	}
	m_pDeviceContext.Release();
	m_bCallbackDeviceIsSet = false;

#if (1 && _DEBUG)
	if (m_pDevice) {
		ID3D11Debug* pDebugDevice = nullptr;
		HRESULT hr2 = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDebugDevice));
		if (S_OK == hr2) {
			hr2 = pDebugDevice->ReportLiveDeviceObjects(D3D11_RLDO_DETAIL | D3D11_RLDO_IGNORE_INTERNAL);
			ASSERT(S_OK == hr2);
		}
		SAFE_RELEASE(pDebugDevice);
	}
#endif

	m_pDevice.Release();
}

void CDX11VideoProcessor::ReleaseSwapChain()
{
	if (m_pDXGISwapChain1) {
		m_pDXGISwapChain1->SetFullscreenState(FALSE, nullptr);
	}
	m_pDXGIOutput.Release();
	m_pDXGISwapChain4.Release();
	m_pDXGISwapChain1.Release();

	m_MaxDisplayLuminance = 0;
}

UINT CDX11VideoProcessor::GetPostScaleSteps()
{
	UINT nSteps = m_pPostScaleShaders.size();
	if (m_pPSCorrection) {
		nSteps++;
	}
	if (m_pPSHDR10ToneMapping) {
		nSteps++;
	}
	if (m_pPSHalfOUtoInterlace) {
		nSteps++;
	}
	if (m_bFinalPass) {
		nSteps++;
	}
	return nSteps;
}

HRESULT CDX11VideoProcessor::CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid)
{
	if (!m_pDevice || !ppPixelShader) {
		return E_POINTER;
	}

	LPVOID data;
	DWORD size;
	HRESULT hr = GetDataFromResource(data, size, resid);
	if (FAILED(hr)) {
		return hr;
	}

	return m_pDevice->CreatePixelShader(data, size, nullptr, ppPixelShader);
}

void CDX11VideoProcessor::SetShaderConvertColorParams()
{
	mp_cmat cmatrix;
	// HDR that stays PQ/HLG encoded is not handled by the linear-light shader code, so there the
	// saturation stays in the matrix. Must match the conditions in GetShaderConvertColor().
	const bool shaderSat = EffectiveSaturationMode() >= SATMODE_LinearLight && !IsHdrEncodedOutput();
	float linearSaturation = shaderSat ? DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation) : 1.0f;

	if (m_Dovi.bValid) {
		const float brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		const float contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);

		for (int i = 0; i < 3; i++) {
			cmatrix.m[i][0] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 0] * contrast;
			cmatrix.m[i][1] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 1] * contrast;
			cmatrix.m[i][2] = (float)m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix[i * 3 + 2] * contrast;
		}

		for (int i = 0; i < 3; i++) {
			cmatrix.c[i] = brightness;
			for (int j = 0; j < 3; j++) {
				cmatrix.c[i] -= cmatrix.m[i][j] * m_Dovi.msd.ColorMetadata.ycc_to_rgb_offset[j];
			}
		}

		m_PSConvColorData.bEnable = true;
	}
	else {
		mp_csp_params csp_params;
		set_colorspace(m_srcExFmt, csp_params.color);
		csp_params.brightness = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Brightness) / 255;
		csp_params.contrast   = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Contrast);
		csp_params.hue        = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Hue) / 180 * acos(-1);
		csp_params.saturation = DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation);
		if (shaderSat) {
			// applied in the shader in linear light instead of in the YUV->RGB matrix
			csp_params.saturation = 1.0f;
		}
		csp_params.gray       = m_srcParams.CSType == CS_GRAY;

		csp_params.input_bits = csp_params.texture_bits = m_srcParams.CDepth;

		mp_get_csp_matrix(&csp_params, &cmatrix);

		m_PSConvColorData.bEnable =
			m_srcParams.CSType == CS_YUV ||
			m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16 ||
			csp_params.gray ||
			fabs(csp_params.brightness) > 1e-4f || fabs(csp_params.contrast - 1.0f) > 1e-4f ||
			fabs(linearSaturation - 1.0f) > 1e-4f;
	}

	PS_COLOR_TRANSFORM cbuffer = {
		{cmatrix.m[0][0], cmatrix.m[0][1], cmatrix.m[0][2], 0},
		{cmatrix.m[1][0], cmatrix.m[1][1], cmatrix.m[1][2], 0},
		{cmatrix.m[2][0], cmatrix.m[2][1], cmatrix.m[2][2], 0},
		{cmatrix.c[0],    cmatrix.c[1],    cmatrix.c[2],    linearSaturation},
	};

	if (m_srcParams.cformat == CF_GBRP8 || m_srcParams.cformat == CF_GBRP10 || m_srcParams.cformat == CF_GBRP16) {
		std::swap(cbuffer.cm_r.x, cbuffer.cm_r.y); std::swap(cbuffer.cm_r.y, cbuffer.cm_r.z);
		std::swap(cbuffer.cm_g.x, cbuffer.cm_g.y); std::swap(cbuffer.cm_g.y, cbuffer.cm_g.z);
		std::swap(cbuffer.cm_b.x, cbuffer.cm_b.y); std::swap(cbuffer.cm_b.y, cbuffer.cm_b.z);
	}
	else if (m_srcParams.CSType == CS_GRAY) {
		cbuffer.cm_g.x = cbuffer.cm_g.y;
		cbuffer.cm_g.y = 0;
		cbuffer.cm_b.x = cbuffer.cm_b.z;
		cbuffer.cm_b.z = 0;
	}

	if (m_PSConvColorData.pConstants) {
		m_pDeviceContext->UpdateSubresource(m_PSConvColorData.pConstants, 0, nullptr, &cbuffer, 0, 0);
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_PSConvColorData.pConstants));
	}
}

// The peak that the HDR to SDR conversion maps onto the display's white: what the file claims,
// clamped to something usable.  0 means the Fixed method, which leaves the fixed curve in place.
float CDX11VideoProcessor::GetSdrToneMappingPeak() const
{
	if (!m_bSdrToneMapping) {
		return 0.0f;
	}
	const bool useCur = m_hdr10.bValid || m_hdr10.hdr10.MaxContentLightLevel > 0;
	const float maxCLL = useCur
		? static_cast<float>(m_hdr10.hdr10.MaxContentLightLevel)
		: (m_lastHdr10.bValid ? static_cast<float>(m_lastHdr10.hdr10.MaxContentLightLevel) : 0.0f);
	const float maxMaster = m_hdr10.bValid
		? static_cast<float>(m_hdr10.hdr10.MaxMasteringLuminance)
		: (m_lastHdr10.bValid ? static_cast<float>(m_lastHdr10.hdr10.MaxMasteringLuminance) : 0.0f);
	return SdrToneMappingPeakNits(
		maxCLL,
		maxMaster, // in nits, as CopySample stores it
		m_Dovi.bValid ? &m_Dovi.msd : nullptr,
		m_iSDRDisplayNits);
}

// Tuning of the per-frame peak measurement
constexpr UINT  kHdrHistBins       = 1024;    // must match HIST_BINS in cs_hdr_hist.hlsl and cs_hdr_resolve.hlsl
constexpr float kHdrPeakFraction   = 5.0e-5f; // 99.995% percentile: the brightest 0.005% is ignored (more sensitive to sparkles than 0.01%)
constexpr float kHdrReleaseSeconds = 1.0f;    // time for the peak to relax towards a lower measurement, with no window
constexpr float kHdrSceneCutPQ     = 0.10f;   // a change larger than this (in PQ) is taken as a scene change
constexpr float kHdrNoSceneCutPQ   = 2.0f;    // more than any change in mean PQ can be: the window never restarts
constexpr UINT  kHdrStateHead      = 5;       // must match STATE_HEAD in cs_hdr_resolve.hlsl
constexpr UINT  kHdrWindowFrames   = 512;     // must match WINDOW_SIZE in cs_hdr_resolve.hlsl

bool CDX11VideoProcessor::HdrMeasureSupported() const
{
	return m_pDevice && m_pDevice->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0;
}

HRESULT CDX11VideoProcessor::InitHdrMeasure()
{
	if (m_pHdrStateBuffer) {
		return S_OK;
	}
	if (!HdrMeasureSupported()) {
		return E_NOTIMPL;
	}

	auto CreateCS = [this](CComPtr<ID3D11ComputeShader>& pShader, UINT resid) {
		LPVOID data;
		DWORD size;
		HRESULT hr = GetDataFromResource(data, size, resid);
		if (SUCCEEDED(hr)) {
			hr = m_pDevice->CreateComputeShader(data, size, nullptr, &pShader);
		}
		return hr;
	};

	HRESULT hr = CreateCS(m_pCSHdrHist, IDF_CS_11_HDR_HIST);
	if (SUCCEEDED(hr)) {
		hr = CreateCS(m_pCSHdrResolve, IDF_CS_11_HDR_RESOLVE);
	}

	// the histogram, one counter per bin
	if (SUCCEEDED(hr)) {
		const UINT zeros[kHdrHistBins] = {};
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(zeros),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_UNORDERED_ACCESS,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = sizeof(UINT),
		};
		const D3D11_SUBRESOURCE_DATA init = { zeros, 0, 0 };
		hr = m_pDevice->CreateBuffer(&desc, &init, &m_pHdrHistBuffer);
	}
	if (SUCCEEDED(hr)) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = kHdrHistBins;
		hr = m_pDevice->CreateUnorderedAccessView(m_pHdrHistBuffer, &uavDesc, &m_pHdrHistUAV);
	}

	// the smoothed result and the window of frame peaks (see the layout in cs_hdr_resolve.hlsl)
	if (SUCCEEDED(hr)) {
		const float zeros[(kHdrStateHead + kHdrWindowFrames) * 4] = {};
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(zeros),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE,
			.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
			.StructureByteStride = 4 * sizeof(float),
		};
		const D3D11_SUBRESOURCE_DATA init = { zeros, 0, 0 };
		hr = m_pDevice->CreateBuffer(&desc, &init, &m_pHdrStateBuffer);
	}
	if (SUCCEEDED(hr)) {
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = kHdrStateHead + kHdrWindowFrames;
		hr = m_pDevice->CreateUnorderedAccessView(m_pHdrStateBuffer, &uavDesc, &m_pHdrStateUAV);
	}
	if (SUCCEEDED(hr)) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = 4;
		hr = m_pDevice->CreateShaderResourceView(m_pHdrStateBuffer, &srvDesc, &m_pHdrStateSRV);
	}

	// constants for the two passes
	if (SUCCEEDED(hr)) {
		D3D11_BUFFER_DESC desc = {
			.ByteWidth = sizeof(HdrMeasureConstants_t),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		hr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrMeasureConstants);
		if (SUCCEEDED(hr)) {
			desc.ByteWidth = sizeof(HdrResolveConstants_t);
			hr = m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrResolveConstants);
		}
	}

	// for the statistics only, so that a failure here is not fatal
	{
		const D3D11_BUFFER_DESC desc = {
			.ByteWidth = 64,
			.Usage = D3D11_USAGE_STAGING,
			.CPUAccessFlags = D3D11_CPU_ACCESS_READ,
		};
		m_pDevice->CreateBuffer(&desc, nullptr, &m_pHdrStateStaging);
	}

	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitHdrMeasure() : failed with error {}", HR2Str(hr));
		ReleaseHdrMeasure();
		return hr;
	}

	DLog(L"CDX11VideoProcessor::InitHdrMeasure() : ready");
	return S_OK;
}

void CDX11VideoProcessor::ReleaseHdrMeasure()
{
	m_bSdrMeasureActive = false;
	m_bHdrLocalMeasureActive = false;
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
	m_fHdrSmoothedPeakNits = 0.0f;

	m_pHdrStateStaging.Release();
	m_pHdrResolveConstants.Release();
	m_pHdrMeasureConstants.Release();
	m_pHdrStateSRV.Release();
	m_pHdrStateUAV.Release();
	m_pHdrStateBuffer.Release();
	m_pHdrHistUAV.Release();
	m_pHdrHistBuffer.Release();
	m_pCSHdrResolve.Release();
	m_pCSHdrHist.Release();
}

void CDX11VideoProcessor::ResetHdrMeasureState()
{
	if (m_pHdrStateBuffer && m_pDeviceContext) {
		const float zeros[4] = {};
		const D3D11_BOX box = { 0, 0, 0, sizeof(zeros), 1, 1 }; // clears state[0], setting initialized = 0
		m_pDeviceContext->UpdateSubresource(m_pHdrStateBuffer, 0, &box, zeros, sizeof(zeros), 0);
	}
	m_bHdrStatsCopyPending = false;
	m_fHdrMeasuredPeakNits = 0.0f;
	m_fHdrSmoothedPeakNits = 0.0f;
	m_bHdrMeasuredValid = false;
	m_HdrMeasureSampleId = UINT_MAX;
	m_bHdrMeasuredSecond = false;
}

// Measures the frame the conversion is about to process and leaves the smoothed peak in
// m_pHdrStateBuffer, where the measuring variant of the conversion shader picks it up.
void CDX11VideoProcessor::CropMeasureRect(CRect& r, const PictureArea_t& area) const
{
	const PictureArea_t out = MapAreaToOutput(area, m_measureRotation, m_measureFlip);
	const CRect& p = m_measurePicture; // may be larger than r when the picture is zoomed past the window
	CRect active(
		p.left + std::lround(out.left * p.Width()),
		p.top + std::lround(out.top * p.Height()),
		p.left + std::lround(out.right * p.Width()),
		p.top + std::lround(out.bottom * p.Height())
	);
	active.IntersectRect(active, r);
	if (!active.IsRectEmpty()) {
		r = active;
	}
}

HRESULT CDX11VideoProcessor::MeasureHdrPeak(const Tex2D_t& tex, const CRect& rect, const bool second)
{
	if (!(m_bSdrMeasureActive || m_bHdrLocalMeasureActive) || !m_pHdrStateBuffer || !tex.pShaderResource) {
		return E_ABORT;
	}
	if (m_bHdrMeasuredValid && m_HdrMeasureSampleId == m_SampleCounter && (!second || m_bHdrMeasuredSecond)) {
		return S_OK;
	}

	CRect r;
	r.IntersectRect(rect, CRect(0, 0, tex.desc.Width, tex.desc.Height));
	// Dolby Vision L5 offsets and the detected area describe the unrotated picture
	if (m_Dovi.bValid && m_DoviExtensionMetadata.L5.present && m_srcWidth > 0 && m_srcHeight > 0 && !m_srcRect.IsRectEmpty()) {
		const auto& l5 = m_DoviExtensionMetadata.L5;
		CRect srcActive(
			static_cast<LONG>(l5.left_offset),
			static_cast<LONG>(l5.top_offset),
			static_cast<LONG>(m_srcWidth) - static_cast<LONG>(l5.right_offset),
			static_cast<LONG>(m_srcHeight) - static_cast<LONG>(l5.bottom_offset)
		);
		srcActive.IntersectRect(srcActive, m_srcRect);
		if (!srcActive.IsRectEmpty()) {
			const float w = static_cast<float>(m_srcRect.Width());
			const float h = static_cast<float>(m_srcRect.Height());
			CropMeasureRect(r, { (srcActive.left - m_srcRect.left) / w, (srcActive.top - m_srcRect.top) / h,
				(srcActive.right - m_srcRect.left) / w, (srcActive.bottom - m_srcRect.top) / h });
		}
	}
	else if (!m_ActiveAreaDetector.Current().IsFull()) {
		const auto aa = m_ActiveAreaDetector.Current();
		constexpr float W = CActiveAreaDetector::WIDTH;
		constexpr float H = CActiveAreaDetector::HEIGHT;
		CropMeasureRect(r, { aa.left / W, aa.top / H, aa.right / W, aa.bottom / H });
	}
	if (r.IsRectEmpty()) {
		return S_FALSE;
	}

	const REFERENCE_TIME avgDur = m_rtAvgTimePerFrame > 0 ? m_rtAvgTimePerFrame : m_pFilter->m_FrameStats.GetAverageFrameDuration();
	float frameTime = avgDur > 0 ? static_cast<float>(avgDur) / 10000000.0f : 1.0f / 24.0f;
	if (m_bDeintDouble && m_bInterlaced && m_D3D11VP.IsReady()) {
		frameTime *= 0.5f; // two Render() calls per source frame
	}
	frameTime = std::clamp(frameTime, 1.0f / 120.0f, 0.1f);

	const HdrMeasureConstants_t measureConstants = {
		{ static_cast<UINT>(r.left), static_cast<UINT>(r.top) },
		{ static_cast<UINT>(r.Width()), static_cast<UINT>(r.Height()) }
	};
	// the peak is the mean of the frame peaks over the window, restarted at a scene change if
	// that is wanted.  madVR never restarts it, so off is what matches madVR.
	const HdrResolveConstants_t resolveConstants = {
		frameTime, kHdrReleaseSeconds, m_bSdrPeakSceneCuts ? kHdrSceneCutPQ : kHdrNoSceneCutPQ, kHdrPeakFraction,
		m_iSdrPeakWindowMs / 1000.0f, m_bSdrMeasureActive ? static_cast<float>(m_iSdrPeakFloorNits) : 0.0f
	};
	m_pDeviceContext->UpdateSubresource(m_pHdrMeasureConstants, 0, nullptr, &measureConstants, 0, 0);
	m_pDeviceContext->UpdateSubresource(m_pHdrResolveConstants, 0, nullptr, &resolveConstants, 0, 0);

	// the previous pass may have left this texture bound as the render target
	m_pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);

	// pass 1: histogram of the frame
	ID3D11ShaderResourceView* pSRV = tex.pShaderResource;
	ID3D11UnorderedAccessView* pUAVs[2] = { m_pHdrHistUAV, m_pHdrStateUAV };
	m_pDeviceContext->CSSetShader(m_pCSHdrHist, nullptr, 0);
	m_pDeviceContext->CSSetShaderResources(0, 1, &pSRV);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, &m_pHdrMeasureConstants.p);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 1, pUAVs, nullptr);
	m_pDeviceContext->Dispatch((r.Width() + 31) / 32, (r.Height() + 31) / 32, 1);

	// pass 2: the peak from the histogram, smoothed over time
	pSRV = nullptr;
	m_pDeviceContext->CSSetShaderResources(0, 1, &pSRV);
	m_pDeviceContext->CSSetShader(m_pCSHdrResolve, nullptr, 0);
	m_pDeviceContext->CSSetConstantBuffers(0, 1, &m_pHdrResolveConstants.p);
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 2, pUAVs, nullptr);
	m_pDeviceContext->Dispatch(1, 1, 1);

	// leave nothing bound: the state buffer is read as a shader resource next
	ID3D11UnorderedAccessView* pNullUAVs[2] = {};
	m_pDeviceContext->CSSetUnorderedAccessViews(0, 2, pNullUAVs, nullptr);
	m_pDeviceContext->CSSetShader(nullptr, nullptr, 0);

	m_bHdrMeasuredValid = true;
	m_HdrMeasureSampleId = m_SampleCounter;
	m_bHdrMeasuredSecond = second;

	return S_OK;
}

// Picks up the result of an earlier frame for the statistics. Never waits.
void CDX11VideoProcessor::ReadHdrMeasureStats()
{
	if (!m_bShowStats || !m_pHdrStateStaging || !m_pHdrStateBuffer) {
		m_bHdrStatsCopyPending = false;
		return;
	}

	if (m_bHdrStatsCopyPending) {
		D3D11_MAPPED_SUBRESOURCE mr;
		const HRESULT hr = m_pDeviceContext->Map(m_pHdrStateStaging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr);
		if (SUCCEEDED(hr)) {
			const float* p = static_cast<const float*>(mr.pData); // see the layout in cs_hdr_resolve.hlsl
			m_fHdrMeasuredPeakNits = p[4];
			m_fHdrSmoothedPeakNits = p[6];
			m_pDeviceContext->Unmap(m_pHdrStateStaging, 0);
			m_bHdrStatsCopyPending = false;
		} else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
			m_bHdrStatsCopyPending = false;
		}
	}

	if (!m_bHdrStatsCopyPending) {
		const D3D11_BOX box = { 0, 0, 0, 64, 1, 1 }; // the head of the state, not the window behind it
		m_pDeviceContext->CopySubresourceRegion(m_pHdrStateStaging, 0, 0, 0, 0, m_pHdrStateBuffer, 0, &box);
		m_bHdrStatsCopyPending = true;
	}
}

void CDX11VideoProcessor::SetShaderLuminanceParams()
{
	const float peak = GetSdrToneMappingPeak();
	m_fLastSdrPeak = peak;
	FLOAT cbuffer[4] = { 10000.0f / m_iSDRDisplayNits, peak, 0, 0 };

	if (m_pCorrectionConstants) {
		m_pDeviceContext->UpdateSubresource(m_pCorrectionConstants, 0, nullptr, &cbuffer, 0, 0);
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pCorrectionConstants));
	}
}

// Dolby Vision with L1 metadata takes ST 2094-10, unless it is set to the HDR method.
int CDX11VideoProcessor::HdrLocalToneMappingType() const
{
	if (m_DoviExtensionMetadata.L1.present && m_iHdrDoviToneMappingType == 6) {
		return 6;
	}
	return m_iHdrLocalToneMappingType;
}

// With the measured peak on, every method gets the measuring variant, which needs shader model 5.0.
// Without it the plain shader tone maps from the metadata.
HRESULT CDX11VideoProcessor::CreateHDR10ToneMappingShader()
{
	m_bHdrLocalMeasureActive = m_bHdrLocalMeasurePeak && HdrMeasureSupported() && SUCCEEDED(InitHdrMeasure());
	return CreatePShaderFromResource(&m_pPSHDR10ToneMapping,
		m_bHdrLocalMeasureActive ? IDF_PS_11_HDR10_TONEMAP_MEASURED : IDF_PS_11_HDR10_TONEMAP);
}

void CDX11VideoProcessor::SetHDR10ShaderParams(float masteringMinLuminanceNits, float masteringMaxLuminanceNits,
											   float maxCLL, float maxFALL,
											   float displayMaxNits, int toneMappingType)
{
	if (!std::isfinite(masteringMinLuminanceNits) || masteringMinLuminanceNits <= 0.f) masteringMinLuminanceNits = 0.f;
	if (!std::isfinite(masteringMaxLuminanceNits) || masteringMaxLuminanceNits <= 10.f) masteringMaxLuminanceNits = 1000.f;
	if (!std::isfinite(maxCLL) || maxCLL <= 10.f) maxCLL = masteringMaxLuminanceNits;
	if (!std::isfinite(maxFALL) || maxFALL <= 0.f) maxFALL = 0.f;
	if (!std::isfinite(displayMaxNits) || displayMaxNits < 100.f || displayMaxNits > 10000.f) displayMaxNits = 1000.f;
	if (toneMappingType < 1 || toneMappingType > 7) toneMappingType = 1;

	const HDRParamsConstantBuffer_t cbuffer = {
		masteringMinLuminanceNits, masteringMaxLuminanceNits,
		maxCLL, maxFALL,
		displayMaxNits, static_cast<UINT>(toneMappingType)
	};

	if (!m_pPSHDR10ToneMapping) {
		EXECUTE_ASSERT(S_OK == CreateHDR10ToneMappingShader());
		DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::SetHDR10ShaderParams() : m_pPSHDR10ToneMapping({}) created", m_iHdrLocalToneMappingType);

		UpdatePostScaleTexures();
		UpdateStatsStatic(); // whether the peak is measured is only known now
	}

	if (m_pHDR10ToneMappingConstants) {
		if (memcmp(&m_lastHDRParamsConstantBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pHDR10ToneMappingConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pHDR10ToneMappingConstants);
		if (FAILED(result)) {
			DLog(L"SetHDR10ShaderLuminanceParams() failed to create m_pHDR10ToneMappingConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastHDRParamsConstantBuffer = cbuffer;
}

void CDX11VideoProcessor::SetDolbyVisionDynamicParams()
{
	const DoViDynamicConstantsBuffer_t cbuffer = {
		m_DoviExtensionMetadata.L2.trim_chroma_weight - 0.5f, m_DoviExtensionMetadata.L2.trim_saturation_gain - 0.5f,
		m_DoviExtensionMetadata.L2.trim_slope + 0.5f, m_DoviExtensionMetadata.L2.trim_offset - 0.5f, m_DoviExtensionMetadata.L2.trim_power + 0.5f,
		static_cast<UINT>(m_DoviExtensionMetadata.L2.present)
	};

	if (m_pDoViDynamicConstants) {
		if (memcmp(&m_lastDoViDynamicConstantsBuffer, &cbuffer, sizeof(cbuffer)) == 0) {
			return;
		}

		m_pDeviceContext->UpdateSubresource(m_pDoViDynamicConstants, 0, nullptr, &cbuffer, 0, 0);
	} else {
		D3D11_BUFFER_DESC BufferDesc = {
			.ByteWidth = sizeof(cbuffer),
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_CONSTANT_BUFFER,
		};
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		HRESULT result = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoViDynamicConstants);
		if (FAILED(result))
		{
			DLog(L"SetDolbyVisionDynamicParams() failed to create m_pDoViDynamicConstants. Error: {}", result);
		}
		EXECUTE_ASSERT(S_OK == result);
	}

	m_lastDoViDynamicConstantsBuffer = cbuffer;

#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurvesPoly()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_POLY_CURVE polyCurves[3] = {};

	const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
	const float scale_coef = 1.0f / (1u << m_Dovi.msd.Header.coef_log2_denom);

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = polyCurves[c];

		const int num_coef = curve.num_pivots - 1;
		bool has_poly = false;
		bool has_mmr = false;

		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				has_mmr = true;
				// not supported, leave as is
				out.coeffs_data[i].x = 0.0f;
				out.coeffs_data[i].y = 1.0f;
				out.coeffs_data[i].z = 0.0f;
				out.coeffs_data[i].w = 0.0f;
				break;
			}
		}

		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &polyCurves, sizeof(polyCurves));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(polyCurves), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &polyCurves, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetShaderDoviCurves()
{
	ASSERT(m_Dovi.bValid);

	PS_DOVI_CURVE cbuffer[3] = {};

	for (int c = 0; c < 3; c++) {
		const auto& curve = m_Dovi.msd.Mapping.curves[c];
		auto& out = cbuffer[c];

		bool has_poly = false, has_mmr = false, mmr_single = true;
		uint32_t mmr_idx = 0, min_order = 3, max_order = 1;

		const float scale_coef = 1.0f / (1 << m_Dovi.msd.Header.coef_log2_denom);
		const int num_coef = curve.num_pivots - 1;
		for (int i = 0; i < num_coef; i++) {
			switch (curve.mapping_idc[i]) {
			case 0: // polynomial
				has_poly = true;
				out.coeffs_data[i].x = scale_coef * curve.poly_coef[i][0];
				out.coeffs_data[i].y = (curve.poly_order[i] >= 1) ? scale_coef * curve.poly_coef[i][1] : 0.0f;
				out.coeffs_data[i].z = (curve.poly_order[i] >= 2) ? scale_coef * curve.poly_coef[i][2] : 0.0f;
				out.coeffs_data[i].w = 0.0f; // order=0 signals polynomial
				break;
			case 1: // mmr
				min_order = std::min<int>(min_order, curve.mmr_order[i]);
				max_order = std::max<int>(max_order, curve.mmr_order[i]);
				mmr_single = !has_mmr;
				has_mmr = true;
				out.coeffs_data[i].x = scale_coef * curve.mmr_constant[i];
				out.coeffs_data[i].y = static_cast<float>(mmr_idx);
				out.coeffs_data[i].w = static_cast<float>(curve.mmr_order[i]);
				for (int j = 0; j < curve.mmr_order[i]; j++) {
					// store weights per order as two packed float4s
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][0];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][1];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][2];
					out.mmr_data[mmr_idx].w = 0.0f; // unused
					mmr_idx++;
					out.mmr_data[mmr_idx].x = scale_coef * curve.mmr_coef[i][j][3];
					out.mmr_data[mmr_idx].y = scale_coef * curve.mmr_coef[i][j][4];
					out.mmr_data[mmr_idx].z = scale_coef * curve.mmr_coef[i][j][5];
					out.mmr_data[mmr_idx].w = scale_coef * curve.mmr_coef[i][j][6];
					mmr_idx++;
				}
				break;
			}
		}

		const float scale = 1.0f / ((1 << m_Dovi.msd.Header.bl_bit_depth) - 1);
		const int n = curve.num_pivots - 2;
		for (int i = 0; i < n; i++) {
			out.pivots_data[i].x = scale * curve.pivots[i + 1];
		}
		for (int i = n; i < 7; i++) {
			out.pivots_data[i].x = 1e9f;
		}

		if (has_poly) {
			out.params.methods = PS_RESHAPE_POLY;
		}
		if (has_mmr) {
			out.params.methods |= PS_RESHAPE_MMR;
			out.params.mmr_single = mmr_single;
			out.params.min_order = min_order;
			out.params.max_order = max_order;
		}
	}

	HRESULT hr;

	if (m_pDoviCurvesConstantBuffer) {
		D3D11_MAPPED_SUBRESOURCE mr;
		hr = m_pDeviceContext->Map(m_pDoviCurvesConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
		if (SUCCEEDED(hr)) {
			memcpy(mr.pData, &cbuffer, sizeof(cbuffer));
			m_pDeviceContext->Unmap(m_pDoviCurvesConstantBuffer, 0);
		}
	}
	else {
		D3D11_BUFFER_DESC BufferDesc = { sizeof(cbuffer), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
		D3D11_SUBRESOURCE_DATA InitData = { &cbuffer, 0, 0 };
		hr = m_pDevice->CreateBuffer(&BufferDesc, &InitData, &m_pDoviCurvesConstantBuffer);
	}

	return hr;
}

void CDX11VideoProcessor::UpdateTexParams(int cdepth)
{
	switch (m_iTexFormat) {
	case TEXFMT_AUTOINT:
		if (NeedsHighPrecisionInternalTex()) {
			m_InternalTexFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
		} else {
			m_InternalTexFmt = (cdepth > 8 || m_bVPUseRTXVideoHDR) ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
		}
		break;
	case TEXFMT_8INT:    m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;     break;
	case TEXFMT_10INT:   m_InternalTexFmt = DXGI_FORMAT_R10G10B10A2_UNORM;  break;
	case TEXFMT_16FLOAT: m_InternalTexFmt = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
	default:
		ASSERT(FALSE);
	}
}

void CDX11VideoProcessor::UpdateRenderRect()
{
	m_renderRect.IntersectRect(m_videoRect, m_windowRect);
	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateScalingStrings()
{
	const int w2 = m_videoRect.Width();
	const int h2 = m_videoRect.Height();
	const int k = m_bInterpolateAt50pct ? 2 : 1;
	int w1, h1;
	if (m_iRotation == 90 || m_iRotation == 270) {
		w1 = m_srcRectHeight;
		h1 = m_srcRectWidth;
	} else {
		w1 = m_srcRectWidth;
		h1 = m_srcRectHeight;
	}
	m_strShaderX = (w1 == w2) ? nullptr
		: (w1 > k * w2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
	m_strShaderY = (h1 == h2) ? nullptr
		: (h1 > k * h2)
		? s_Downscaling11ResIDs[m_iDownscaling].description
		: s_Upscaling11ResIDs[m_iUpscaling].description;
}

void CDX11VideoProcessor::CalcStatsParams()
{
	if (m_pDeviceContext && !m_windowRect.IsRectEmpty()) {
		SIZE rtSize = m_windowRect.Size();

		if (S_OK == m_Font3D.CreateFontBitmap(L"Consolas", m_StatsFontH, 0)) {
			SIZE charSize = m_Font3D.GetMaxCharMetric();
			m_StatsRect.right  = m_StatsRect.left + 61 * charSize.cx + 5 + 3;
			m_StatsRect.bottom = m_StatsRect.top + 22 * charSize.cy + 5 + 3;
		}
		m_StatsBackground.Set(m_StatsRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		CalcGraphParams();
		m_Underlay.Set(m_GraphRect, rtSize, D3DCOLOR_ARGB(80, 0, 0, 0));

		m_Lines.ClearPoints(rtSize);
		POINT points[2];
		const int linestep = 20 * m_Yscale;
		for (int y = m_GraphRect.top + (m_Yaxis - m_GraphRect.top) % (linestep); y < m_GraphRect.bottom; y += linestep) {
			points[0] = { m_GraphRect.left,  y };
			points[1] = { m_GraphRect.right, y };
			m_Lines.AddPoints(points, std::size(points), (y == m_Yaxis) ? D3DCOLOR_XRGB(150, 150, 255) : D3DCOLOR_XRGB(100, 100, 255));
		}
		m_Lines.UpdateVertexBuffer();
	}
}

HRESULT CDX11VideoProcessor::MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch)
{
	HRESULT hr = S_FALSE;
	D3D11_MAPPED_SUBRESOURCE mappedResource = {};

	if (m_TexSrcVideo.pTexture2) {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			m_pCopyPlaneFn(m_srcHeight, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);

			hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture2, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (SUCCEEDED(hr)) {
				const UINT cromaH = m_srcHeight / m_srcParams.pDX11Planes->div_chroma_h;
				const int cromaPitch = (m_TexSrcVideo.pTexture3) ? srcPitch / m_srcParams.pDX11Planes->div_chroma_w : srcPitch;
				srcData += srcPitch * m_srcHeight;
				m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
				m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture2, 0);

				if (m_TexSrcVideo.pTexture3) {
					hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture3, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
					if (SUCCEEDED(hr)) {
						srcData += cromaPitch * cromaH;
						m_pCopyPlaneFn(cromaH, (BYTE*)mappedResource.pData, mappedResource.RowPitch, srcData, cromaPitch);
						m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture3, 0);
					}
				}
			}
		}
	} else {
		hr = m_pDeviceContext->Map(m_TexSrcVideo.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			const BYTE* src = (srcPitch < 0) ? srcData + srcPitch * (1 - (int)m_srcLines) : srcData;
			m_pCopyPlaneFn(m_srcLines, (BYTE*)mappedResource.pData, mappedResource.RowPitch, src, srcPitch);
			m_pDeviceContext->Unmap(m_TexSrcVideo.pTexture, 0);
		}
	}

	return hr;
}

HRESULT CDX11VideoProcessor::SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext)
{
	DLog(L"CDX11VideoProcessor::SetDevice()");

	ReleaseSwapChain();
	m_pDXGIFactory2.Release();
	ReleaseDevice();

	CheckPointer(pDevice, E_POINTER);

	HRESULT hr = pDevice->QueryInterface(IID_PPV_ARGS(&m_pDevice));
	if (FAILED(hr)) {
		return hr;
	}
	if (pContext) {
		hr = pContext->QueryInterface(IID_PPV_ARGS(&m_pDeviceContext));
		if (FAILED(hr)) {
			return hr;
		}
	} else {
		m_pDevice->GetImmediateContext1(&m_pDeviceContext);
	}

	// for d3d11 subtitles
	CComQIPtr<ID3D10Multithread> pMultithread(m_pDeviceContext);
	if (pMultithread) {
		pMultithread->SetMultithreadProtected(TRUE);
	}

	CComPtr<IDXGIDevice> pDXGIDevice;
	hr = m_pDevice->QueryInterface(IID_PPV_ARGS(&pDXGIDevice));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIDevice) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	CComPtr<IDXGIAdapter> pDXGIAdapter;
	hr = pDXGIDevice->GetAdapter(&pDXGIAdapter);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetAdapter(IDXGIAdapter) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	DXGI_ADAPTER_DESC dxgiAdapterDesc = {};
	hr = pDXGIAdapter->GetDesc(&dxgiAdapterDesc);
	if (SUCCEEDED(hr)) {
		m_VendorId = dxgiAdapterDesc.VendorId;
		m_strAdapterDescription = std::format(L"{} ({:04X}:{:04X})", dxgiAdapterDesc.Description, dxgiAdapterDesc.VendorId, dxgiAdapterDesc.DeviceId);
		DLog(L"Graphics DXGI adapter: {}", m_strAdapterDescription);
	}

	HRESULT hr2 = m_D3D11VP.InitVideoDevice(m_pDevice, m_pDeviceContext, m_VendorId);
	DLogIf(FAILED(hr2), L"CDX11VideoProcessor::SetDevice() : InitVideoDevice failed with error {}", HR2Str(hr2));

	D3D11_SAMPLER_DESC SampDesc = {};
	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	SampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	SampDesc.MinLOD = 0;
	SampDesc.MaxLOD = D3D11_FLOAT32_MAX;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerPoint));

	SampDesc.Filter = D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT; // linear interpolation for magnification
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerLinear));

	SampDesc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT; // linear min/mag clamp for 1D/3D LUTs
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerLinearClamp));

	SampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	SampDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	SampDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateSamplerState(&SampDesc, &m_pSamplerDither));

	D3D11_BLEND_DESC bdesc = {};
	bdesc.RenderTarget[0].BlendEnable = TRUE;
	bdesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
	bdesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
	bdesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
	bdesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	bdesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBlendState(&bdesc, &m_pAlphaBlendState));

	LPVOID data;
	DWORD size;
	EXECUTE_ASSERT(S_OK == GetDataFromResource(data, size, IDF_VS_11_SIMPLE));
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateVertexShader(data, size, nullptr, &m_pVS_Simple));

	D3D11_INPUT_ELEMENT_DESC Layout[] = {
		{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0,  0, D3D11_INPUT_PER_VERTEX_DATA, 0},
		{"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}
	};
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateInputLayout(Layout, std::size(Layout), data, size, &m_pVSimpleInputLayout));

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_Simple, IDF_PS_11_SIMPLE));
	CreatePShaderFromResource(&m_pPSDeband, IDF_PS_11_DEBAND); // optional: without it the debanding stays off
	CreatePShaderFromResource(&m_pPSFadeDown, IDF_PS_11_FADE_DOWNSAMPLE);

#if TEST_SHADER
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_TEST, IDF_PS_11_TEST));
#endif

	D3D11_BUFFER_DESC BufferDesc = { sizeof(VERTEX) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pVertexBuffer));

	BufferDesc = { sizeof(FLOAT) * 4 * 2, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pResizeShaderConstantBuffer));

	BufferDesc = { sizeof(FLOAT) * 4, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pHalfOUtoInterlaceConstantBuffer));
	BufferDesc = { sizeof(PS_FINAL_PASS_CONSTANTS), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pFinalPassConstantBuffer));

	BufferDesc = { sizeof(PS_EXTSHADER_CONSTANTS), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	EXECUTE_ASSERT(S_OK == m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pPostScaleConstants));

	BufferDesc = { sizeof(PS_DEBAND_CONSTANTS), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pDebandConstants);
	BufferDesc = { sizeof(PS_FADE_CONSTANTS), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
	m_pDevice->CreateBuffer(&BufferDesc, nullptr, &m_pFadeConstants);

	CComPtr<IDXGIFactory1> pDXGIFactory1;
	hr = pDXGIAdapter->GetParent(IID_PPV_ARGS(&pDXGIFactory1));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : GetParent(IDXGIFactory1) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	hr = pDXGIFactory1->QueryInterface(IID_PPV_ARGS(&m_pDXGIFactory2));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::SetDevice() : QueryInterface(IDXGIFactory2) failed with error {}", HR2Str(hr));
		ReleaseDevice();
		return hr;
	}

	HRESULT hr3 = m_Font3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
	DLogIf(FAILED(hr3), L"m_Font3D.InitDeviceObjects() failed with error {}", HR2Str(hr3));
	if (SUCCEEDED(hr3)) {
		hr3 = m_StatsBackground.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Rect3D.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Underlay.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_Lines.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		hr3 = m_SyncLine.InitDeviceObjects(m_pDevice, m_pDeviceContext);
		DLogIf(FAILED(hr3), L"Geometric primitives InitDeviceObjects() failed with error {}", HR2Str(hr3));
	}
	ASSERT(S_OK == hr3);

	if (!m_sLut3DPath.empty()) {
		LoadLut3DFile(m_sLut3DPath);
	}
	FillDisplayParams();

	if (m_pFilter->m_inputMT.IsValid()) {
		if (!InitMediaType(&m_pFilter->m_inputMT)) {
			ReleaseDevice();
			return E_FAIL;
		}
	}

	if (m_hWnd && !m_pDXGISwapChain1) {
		hr = InitSwapChain(false);
		if (FAILED(hr)) {
			ReleaseDevice();
			return hr;
		}
	}

	SetCallbackDevice();
	UpdateSubPic();

	SetStereo3dTransform(m_iStereo3dTransform);

	HRESULT hr4 = m_TexDither.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, dither_size, dither_size, Tex2D_DynamicShaderWrite);
	if (S_OK == hr4) {
		hr4 = GetDataFromResource(data, size, IDF_DITHER_32X32_FLOAT16);
		if (S_OK == hr4) {
			D3D11_MAPPED_SUBRESOURCE mappedResource;
			hr4 = m_pDeviceContext->Map(m_TexDither.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
			if (S_OK == hr4) {
				uint16_t* src = (uint16_t*)data;
				BYTE* dst = (BYTE*)mappedResource.pData;
				for (UINT y = 0; y < dither_size; y++) {
					uint16_t* pUInt16 = reinterpret_cast<uint16_t*>(dst);
					for (UINT x = 0; x < dither_size; x++) {
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
						*pUInt16++ = src[x];
					}
					src += dither_size;
					dst += mappedResource.RowPitch;
				}
				m_pDeviceContext->Unmap(m_TexDither.pTexture, 0);
			}
		}
		if (FAILED(hr4)) {
			m_TexDither.Release();
		}
	}

	m_pFilter->OnDisplayModeChange();
	UpdateStatsStatic();
	UpdateStatsByWindow();
	UpdateStatsByDisplay();

	return hr;
}

HRESULT CDX11VideoProcessor::InitSwapChain(bool bWindowChanged)
{
	DLog(L"CDX11VideoProcessor::InitSwapChain() - {}", m_pFilter->m_bExclusiveScreen ? L"fullscreen" : L"window");
	CheckPointer(m_pDXGIFactory2, E_FAIL);

	ReleaseSwapChain();

	auto bFullscreenChange = m_bExclusiveScreen != m_pFilter->m_bExclusiveScreen;
	m_bExclusiveScreen = m_pFilter->m_bExclusiveScreen;

	if (bFullscreenChange || bWindowChanged) {
		HandleHDRToggle();
		UpdateBitmapShader();

		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR10orHLG()) {
			m_bHdrAllowSwitchDisplay = false;
			InitMediaType(&m_pFilter->m_inputMT);
			m_bHdrAllowSwitchDisplay = true;

			if (m_pDXGISwapChain1) {
				DLog(L"CDX11VideoProcessor::InitSwapChain() - SwapChain was created during the call to InitMediaType(), exit");
				return S_OK;
			}
		}
	}

	const auto bHdrOutput = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR);
	const auto b10BitOutput = bHdrOutput || Preferred10BitOutput();
	m_SwapChainFmt = b10BitOutput ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;

	HRESULT hr = S_OK;
	DXGI_SWAP_CHAIN_DESC1 desc1 = {};

	if (m_bExclusiveScreen) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTONEAREST), &mi);
		const CRect rc(mi.rcMonitor);

		desc1.Width = rc.Width();
		desc1.Height = rc.Height();
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = bHdrOutput ? 6 : 2;
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = IsWindows10OrGreater() ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreenDesc = {};
		fullscreenDesc.RefreshRate.Numerator = 0;
		fullscreenDesc.RefreshRate.Denominator = 1;
		fullscreenDesc.Windowed = FALSE;

		g_bCreateSwapChain = true;
		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, &fullscreenDesc, nullptr, &m_pDXGISwapChain1);
		g_bCreateSwapChain = false;
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd(fullscreen) failed with error {}", HR2Str(hr));

		m_lastFullscreenHMonitor = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY);
	}
	else {
		desc1.Width = std::max(8, m_windowRect.Width());
		desc1.Height = std::max(8, m_windowRect.Height());
		desc1.Format = m_SwapChainFmt;
		desc1.SampleDesc.Count = 1;
		desc1.SampleDesc.Quality = 0;
		desc1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		if ((m_iSwapEffect == SWAPEFFECT_Flip && IsWindows8OrGreater()) || bHdrOutput) {
			desc1.BufferCount = bHdrOutput ? 6 : 2;
			desc1.Scaling = DXGI_SCALING_NONE;
			desc1.SwapEffect = IsWindows10OrGreater() ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		} else { // SWAPEFFECT_Discard or Windows 7
			desc1.BufferCount = 1;
			desc1.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		}
		desc1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

		DLogIf(m_windowRect.Width() < 8 || m_windowRect.Height() < 8,
			L"CDX11VideoProcessor::InitSwapChain() : Invalid window size {}x{}, use {}x{}",
			m_windowRect.Width(), m_windowRect.Height(), desc1.Width, desc1.Height);

		hr = m_pDXGIFactory2->CreateSwapChainForHwnd(m_pDevice, m_hWnd, &desc1, nullptr, nullptr, &m_pDXGISwapChain1);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::InitSwapChain() : CreateSwapChainForHwnd() failed with error {}", HR2Str(hr));

		m_lastFullscreenHMonitor = nullptr;
	}

	if (m_pDXGISwapChain1) {
		m_UsedSwapEffect = desc1.SwapEffect;

		HRESULT hr2 = m_pDXGISwapChain1->GetContainingOutput(&m_pDXGIOutput);

		m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (bHdrOutput) {
			hr2 = m_pDXGISwapChain1->QueryInterface(IID_PPV_ARGS(&m_pDXGISwapChain4));
		}

		QueryDisplayOutputDesc1(bHdrOutput, true);
		UpdateAutoProfile();
	}

	return hr;
}

BOOL CDX11VideoProcessor::VerifyMediaType(const CMediaType* pmt)
{
	const auto& FmtParams = GetFmtConvParams(pmt);
	if (FmtParams.VP11Format == DXGI_FORMAT_UNKNOWN && FmtParams.DX11Format == DXGI_FORMAT_UNKNOWN) {
		return FALSE;
	}

	const BITMAPINFOHEADER* pBIH = GetBIHfromVIHs(pmt);
	if (!pBIH) {
		return FALSE;
	}

	if (pBIH->biWidth <= 0 || !pBIH->biHeight) {
		return FALSE;
	}

	return TRUE;
}

bool CDX11VideoProcessor::HandleHDRToggle()
{
	CAutoLock cRendererLock(&m_HDRToggleLock);

	m_bHdrDisplaySwitching = true;
	bool bRet = false;
	bool bEnableHDR = false;

	if (!m_bHDRModeChangeOutside) {
		if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR()) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(m_lastFullscreenHMonitor ? m_lastFullscreenHMonitor : MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				if (displayConfig.HDRSupported() && m_iHdrToggleDisplay) {
					bool bHDREnabled = false;
					std::wstring deviceName(mi.szDevice);
					if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
						bHDREnabled = it->second;
					}

					const bool bNeedToggleOn = !displayConfig.HDREnabled() &&
											   (m_iHdrToggleDisplay == HDRTD_On || m_iHdrToggleDisplay == HDRTD_OnOff
											   || m_bExclusiveScreen || m_bFullScreen && (m_iHdrToggleDisplay == HDRTD_On_Fullscreen || m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen));
					const bool bNeedToggleOff = displayConfig.HDREnabled() &&
												!bHDREnabled && (!m_bExclusiveScreen || !m_bFullScreen) && m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen;
					DLog(L"HandleHDRToggle() : {}, {}", bNeedToggleOn, bNeedToggleOff);
					if (bNeedToggleOn) {
						bRet = ToggleHDR(displayConfig, true);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR ON failed");

						if (bRet) {
							bEnableHDR = true;
							m_hdrModeSavedState.try_emplace(std::move(deviceName), false);
						}
					} else if (bNeedToggleOff) {
						bRet = ToggleHDR(displayConfig, false);
						DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

						if (bRet) {
							m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
						}
					}
				}
			}
		} else if (m_iHdrToggleDisplay) {
			MONITORINFOEXW mi = { sizeof(mi) };
			GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
			DisplayConfig_t displayConfig = {};

			if (GetDisplayConfig(mi.szDevice, displayConfig)) {
				// check if HDR was already enabled in Windows before starting
				bool bWindowsHDREnabled = false;
				std::wstring deviceName(mi.szDevice);
				if (auto it = m_hdrModeStartState.find(deviceName); it != m_hdrModeStartState.end()) {
					bWindowsHDREnabled = it->second;
				}

				if (displayConfig.HDRSupported() && displayConfig.HDREnabled() &&
						(!bWindowsHDREnabled || m_iHdrToggleDisplay == HDRTD_OnOff || (m_iHdrToggleDisplay == HDRTD_OnOff_Fullscreen && m_bExclusiveScreen))) {
					bRet = ToggleHDR(displayConfig, false);
					DLogIf(!bRet, L"CDX11VideoProcessor::HandleHDRToggle() : Toggle HDR OFF failed");

					if (bRet) {
						m_hdrModeSavedState.try_emplace(std::move(deviceName), true);
					}
				}
			}
		}
	}

	if (bRet) {
		Sleep(100);
		FillDisplayParams();

		for (int i = 0; i < 5 && bEnableHDR && !m_bHdrDisplayModeEnabled; i++) {
			Sleep(100);
			FillDisplayParams();
		}
	}

	m_bHdrDisplaySwitching = false;

	return bRet;
}

bool CDX11VideoProcessor::ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor)
{
	DLog(L"ToggleHDR() : {} for '{}'", bEnableAdvancedColor, displayConfig.displayName);

	auto GetCurrentDisplayMode = [](LPCWSTR lpszDeviceName) -> std::optional<DEVMODEW> {
		DEVMODEW devmode = {};
		devmode.dmSize = sizeof(DEVMODEW);
		auto ret = EnumDisplaySettingsW(lpszDeviceName, ENUM_CURRENT_SETTINGS, &devmode);
		if (ret) {
			return devmode;
		}

		return {};
	};

	auto beforeModeOpt = GetCurrentDisplayMode(displayConfig.displayName);

	LONG ret = 1;

	if (IsWindows11_24H2OrGreater()) {
		DISPLAYCONFIG_SET_HDR_STATE setHdrState = {};
		setHdrState.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(DISPLAYCONFIG_DEVICE_INFO_SET_HDR_STATE);
		setHdrState.header.size = sizeof(setHdrState);
		setHdrState.header.adapterId = displayConfig.modeTarget.adapterId;
		setHdrState.header.id = displayConfig.modeTarget.id;
		setHdrState.enableHdr = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setHdrState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_HDR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	} else {
		DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE setColorState = {};
		setColorState.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
		setColorState.header.size = sizeof(setColorState);
		setColorState.header.adapterId = displayConfig.modeTarget.adapterId;
		setColorState.header.id = displayConfig.modeTarget.id;
		setColorState.enableAdvancedColor = bEnableAdvancedColor ? 1 : 0;

		ret = DisplayConfigSetDeviceInfo(&setColorState.header);
		DLogIf(ERROR_SUCCESS != ret, L"ToggleHDR() : DisplayConfigSetDeviceInfo(DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE) with '{}' failed with error {}", bEnableAdvancedColor, HR2Str(HRESULT_FROM_WIN32(ret)));
	}

	if (ret == ERROR_SUCCESS) {
		m_bDisplayModeChangeAfterHDRToggle = true;

		if (beforeModeOpt.has_value()) {
			auto afterModeOpt = GetCurrentDisplayMode(displayConfig.displayName);
			if (afterModeOpt.has_value()) {
				auto& beforeMode = *beforeModeOpt;
				auto& afterMode = *afterModeOpt;
				if (beforeMode.dmPelsWidth != afterMode.dmPelsWidth || beforeMode.dmPelsHeight != afterMode.dmPelsHeight
						|| beforeMode.dmBitsPerPel != afterMode.dmBitsPerPel || beforeMode.dmDisplayFrequency != afterMode.dmDisplayFrequency) {
					DLog(L"ToggleHDR() : Display mode changed from {}x{}@{} to {}x{}@{}, restoring",
						 beforeMode.dmPelsWidth, beforeMode.dmPelsHeight, beforeMode.dmDisplayFrequency,
						 afterMode.dmPelsWidth, afterMode.dmPelsHeight, afterMode.dmDisplayFrequency);

					auto ret = ChangeDisplaySettingsExW(displayConfig.displayName, &beforeMode, nullptr, CDS_FULLSCREEN, nullptr);
					DLogIf(DISP_CHANGE_SUCCESSFUL != ret, L"ToggleHDR() : ChangeDisplaySettingsExW() failed with error {}", HR2Str(HRESULT_FROM_WIN32(ret)));

					m_bDisplayModeChangeAfterHDRToggle = true;
				}
			}
		}
	}

	return ret == ERROR_SUCCESS;
}

BOOL CDX11VideoProcessor::InitMediaType(const CMediaType* pmt)
{
	DLog(L"CDX11VideoProcessor::InitMediaType()");

	if (!VerifyMediaType(pmt)) {
		return FALSE;
	}

	ReleaseVP();

	auto FmtParams = GetFmtConvParams(pmt);

	const BITMAPINFOHEADER* pBIH = nullptr;
	m_decExFmt.value = 0;

	if (pmt->formattype == FORMAT_VideoInfo2) {
		const VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)pmt->pbFormat;
		pBIH = &vih2->bmiHeader;
		m_srcRect = vih2->rcSource;
		m_srcAspectRatioX = vih2->dwPictAspectRatioX;
		m_srcAspectRatioY = vih2->dwPictAspectRatioY;
		if (FmtParams.CSType == CS_YUV && (vih2->dwControlFlags & (AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT))) {
			m_decExFmt.value = vih2->dwControlFlags;
			m_decExFmt.SampleFormat = AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT; // ignore other flags
		}
		m_bInterlaced = (vih2->dwInterlaceFlags & AMINTERLACE_IsInterlaced);
		m_rtAvgTimePerFrame = vih2->AvgTimePerFrame;
	}
	else if (pmt->formattype == FORMAT_VideoInfo) {
		const VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)pmt->pbFormat;
		pBIH = &vih->bmiHeader;
		m_srcRect = vih->rcSource;
		m_srcAspectRatioX = 0;
		m_srcAspectRatioY = 0;
		m_bInterlaced = 0;
		m_rtAvgTimePerFrame = vih->AvgTimePerFrame;
	}
	else {
		return FALSE;
	}

	m_pFilter->m_FrameStats.SetStartFrameDuration(m_rtAvgTimePerFrame);
	m_pFilter->m_bValidBuffer = false;

	UINT biWidth  = pBIH->biWidth;
	UINT biHeight = labs(pBIH->biHeight);

	m_srcLines = biHeight * FmtParams.PitchCoeff / 2;
	m_srcPitch = biWidth * FmtParams.Packsize;
	switch (FmtParams.cformat) {
	case CF_YUY2:
	case CF_UYVY:
		m_srcPitch = ALIGN(m_srcPitch, 4);
		break;
	case CF_v210:
		m_srcPitch = ALIGN((biWidth + 5) / 6 * 16, 128);
		break;
	case CF_r210:
		m_srcPitch = ALIGN(m_srcPitch, 256); // 64 pixels
		break;
	default:
		if (pBIH->biCompression == BI_RGB) {
			m_srcPitch = ALIGN(m_srcPitch, 4);
			if (pBIH->biHeight > 0) {
				m_srcPitch = -m_srcPitch;
			}
		}
	}

	UINT origW = biWidth;
	UINT origH = biHeight;
	if (pmt->FormatLength() == VR_EXRADATA_POS + sizeof(VR_Extradata)) {
		const VR_Extradata* vrextra = reinterpret_cast<VR_Extradata*>(pmt->pbFormat + VR_EXRADATA_POS);
		if (vrextra->QueryWidth == pBIH->biWidth && vrextra->QueryHeight == pBIH->biHeight && vrextra->Compression == pBIH->biCompression) {
			origW  = vrextra->FrameWidth;
			origH = abs(vrextra->FrameHeight);
		}
	}

	if (m_srcRect.IsRectNull()) {
		m_srcRect.SetRect(0, 0, origW, origH);
	}
	m_srcRectWidth  = m_srcRect.Width();
	m_srcRectHeight = m_srcRect.Height();

	m_srcExFmt = SpecifyExtendedFormat(m_decExFmt, FmtParams, m_srcRectWidth, m_srcRectHeight);

	bool disableD3D11VP = false;
	switch (FmtParams.cformat) {
	case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12; break;
	case CF_P010:
	case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
	case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
	default:      disableD3D11VP = !m_VPFormats.bOther; break;
	}
	if (m_srcExFmt.VideoTransferMatrix == VIDEOTRANSFERMATRIX_YCgCo || m_Dovi.bValid) {
		disableD3D11VP = true;
	}
	if (FmtParams.CSType == CS_RGB && m_VendorId == PCIV_NVIDIA) {
		// D3D11 VP does not work correctly if RGB32 with odd frame width (source or target) on Nvidia adapters
		disableD3D11VP = true;
	}
	if (disableD3D11VP) {
		FmtParams.VP11Format = DXGI_FORMAT_UNKNOWN;
	}

	const auto frm_gcd = std::gcd(m_srcRectWidth, m_srcRectHeight);
	const auto srcFrameARX = m_srcRectWidth / frm_gcd;
	const auto srcFrameARY = m_srcRectHeight / frm_gcd;

	if (!m_srcAspectRatioX || !m_srcAspectRatioY) {
		m_srcAspectRatioX = srcFrameARX;
		m_srcAspectRatioY = srcFrameARY;
		m_srcAnamorphic = false;
	}
	else {
		const auto ar_gcd = std::gcd(m_srcAspectRatioX, m_srcAspectRatioY);
		m_srcAspectRatioX /= ar_gcd;
		m_srcAspectRatioY /= ar_gcd;
		m_srcAnamorphic = (srcFrameARX != m_srcAspectRatioX || srcFrameARY != m_srcAspectRatioY);
	}

	UpdateUpscalingShaders();
	UpdateDownscalingShaders();

	m_pPSCorrection.Release();
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	m_PSConvColorData.bEnable = false;

	m_pPSHDR10ToneMapping.Release();
	m_pHDR10ToneMappingConstants.Release();
	m_pDoViDynamicConstants.Release();
	m_bSdrMeasureActive = false;
	m_bHdrLocalMeasureActive = false;
	m_iAppliedSuperRes = -1;
	m_lastHDRParamsConstantBuffer = {};
	m_lastDoViDynamicConstantsBuffer = {};
	m_fLastSdrPeak = -1.0f;

	if (m_bHdrAllowSwitchDisplay && m_srcVideoTransferFunction != m_srcExFmt.VideoTransferFunction) {
		auto ret = HandleHDRToggle();
		const bool wantHdrSwapChain = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)
			&& (SourceIsHDR10orHLG() || m_Dovi.bValid || m_bVPUseRTXVideoHDR);
		if (!ret && (wantHdrSwapChain != (m_pDXGISwapChain4 != nullptr))) {
			ret = true;
		}
		if (ret) {
			ReleaseSwapChain();
			Init(m_hWnd, false);
		}
	}

	m_iProfileBitDepth = FmtParams.CDepth;
	UpdateAutoProfile(); // before UpdateTexParams(), the texture precision depends on it
	UpdateTexParams(FmtParams.CDepth);

	if (Preferred10BitOutput() && m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
		ReleaseSwapChain();
		Init(m_hWnd, false);
	}

	m_srcVideoTransferFunction = m_srcExFmt.VideoTransferFunction;
	UpdateAutoProfile();

	m_bShaderVPWanted = NeedsShaderVPForFeatures();
	if (FmtParams.VP11Format != DXGI_FORMAT_UNKNOWN && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN && m_bShaderVPWanted) {
		// The video processor applies saturation in the driver. For the debanding it would scale the picture to the
		// window size (and for HDR keep the PQ encoding) before the debanding pass: the shader video processor
		// gives the debanding the picture at the source size in SDR gamma values.
		// Evaluated after HandleHDRToggle() so HDR staying PQ/HLG encoded keeps D3D11VP active.
		FmtParams.VP11Format = DXGI_FORMAT_UNKNOWN;
	}

	HRESULT hr = E_NOT_VALID_STATE;

	// D3D11 Video Processor
	if (FmtParams.VP11Format != DXGI_FORMAT_UNKNOWN) {
		hr = InitializeD3D11VP(FmtParams, origW, origH, pmt);
		if (SUCCEEDED(hr)) {
			UINT resId = 0;
			m_pCorrectionConstants.Release();
			m_bSdrMeasureActive = false;

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084 && !(m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) && m_bConvertToSdr) {
				if (m_bSdrToneMapping) {
					// a separate shader, so the one used by the Fixed method is untouched
					m_bSdrMeasureActive = m_bSdrMeasurePeak && HdrMeasureSupported() && SUCCEEDED(InitHdrMeasure());
					if (m_bSdrMeasureActive) {
						resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR_TM_MEASURED : IDF_PS_11_FIXCONVERT_PQ_TO_SDR_TM_MEASURED;
						m_strCorrection = L"PQ to SDR, tone mapped, measured";
					} else {
						resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR_TM : IDF_PS_11_FIXCONVERT_PQ_TO_SDR_TM;
						m_strCorrection = L"PQ to SDR, tone mapped";
					}
				} else {
					resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_PQ_TO_SDR;
					m_strCorrection = L"PQ to SDR";
				}
			}
			else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
					resId = IDF_PS_11_CONVERT_HLG_TO_PQ;
					m_strCorrection = L"HLG to PQ";
				}
				else if (m_bConvertToSdr) {
					if (m_bSdrToneMapping) {
						// HLG white is 1000 nits, which is what the peak falls back to without MaxCLL.
						// Measuring each frame is not offered here, since the histogram reads PQ.
						resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR_TM;
						m_strCorrection = L"HLG to SDR, tone mapped";
					} else {
						resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
						m_strCorrection = L"HLG to SDR";
					}
				}
				else if (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020) {
					// HLG compatible with SDR
					resId = IDF_PS_11_FIX_BT2020;
					m_strCorrection = L"Fix BT.2020";
				}
			}
			else if (m_srcExFmt.VideoPrimaries == MFVideoPrimaries_BT2020 && m_srcExFmt.VideoTransferFunction != MFVideoTransFunc_2084) {
				resId = IDF_PS_11_FIX_BT2020;
				m_strCorrection = L"Fix BT.2020";
			}

			if (resId) {
				m_pPSCorrection.Release();
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
				DLogIf(m_pPSCorrection, L"CDX11VideoProcessor::InitMediaType() m_pPSCorrection('{}') created", m_strCorrection);
				SetShaderLuminanceParams();
			}
		}
		else {
			ReleaseVP();
		}
	}

	// Tex Video Processor
	if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
		m_bVPUseRTXVideoHDR = false;
		hr = InitializeTexVP(FmtParams, origW, origH);
		if (SUCCEEDED(hr)) {
			SetShaderConvertColorParams();
			SetShaderLuminanceParams();
		}
	}

	if (SUCCEEDED(hr)) {
		UpdateBitmapShader();
		UpdateTexures();
		UpdatePostScaleTexures();
		UpdateStatsStatic();

		m_pFilter->m_inputMT = *pmt;

		return TRUE;
	}

	return FALSE;
}

HRESULT CDX11VideoProcessor::InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt)
{
	if (!m_D3D11VP.IsVideoDeviceOk()) {
		return E_ABORT;
	}

	const auto& dxgiFormat = params.VP11Format;

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() started with input surface: {}, {} x {}", DXGIFormatToString(dxgiFormat), width, height);

	m_TexSrcVideo.Release();

	const bool bHdrPassthrough = m_bHdrDisplayModeEnabled && (SourceIsHDR10orHLG() || (m_bVPUseRTXVideoHDR && params.CDepth == 8));
	m_D3D11OutputFmt = m_InternalTexFmt;
	const int deinterlacing = m_bInterlaced ? m_iVPDeinterlacing : DEINT_Disable;
	HRESULT hr = m_D3D11VP.InitVideoProcessor(dxgiFormat, width, height, m_srcExFmt, deinterlacing, bHdrPassthrough, m_D3D11OutputFmt);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitVideoProcessor() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_D3D11VP.SetProcAmpValues(&m_DXVA2ProcAmpValues); // the new processor has new filter ranges

	hr = m_D3D11VP.InitInputTextures(m_pDevice);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : InitInputTextures() failed with error {}", HR2Str(hr));
		return hr;
	}

	auto rtxHDR = m_bVPRTXVideoHDR && m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
	m_bVPUseRTXVideoHDR = (m_D3D11VP.SetRTXVideoHDR(rtxHDR) == S_OK);

	m_iAppliedSuperRes = -1;
	SyncSuperRes();

	if (m_hWnd && ((m_bVPUseRTXVideoHDR && !m_pDXGISwapChain4)
			|| (!m_bVPUseRTXVideoHDR && m_pDXGISwapChain4 && !SourceIsHDR()))) {
		InitSwapChain(false);
		InitMediaType(pmt);
		return S_OK;
	}

	hr = m_TexSrcVideo.Create(m_pDevice, dxgiFormat, width, height, Tex2D_DynamicShaderWriteNoSRV);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeD3D11VP() : m_TexSrcVideo.Create() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = dxgiFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11);

	DLog(L"CDX11VideoProcessor::InitializeD3D11VP() completed successfully");

	return S_OK;
}

HRESULT CDX11VideoProcessor::InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height)
{
	const auto& srcDXGIFormat = params.DX11Format;

	DLog(L"CDX11VideoProcessor::InitializeTexVP() started with input surface: {}, {} x {}", DXGIFormatToString(srcDXGIFormat), width, height);

	HRESULT hr = m_TexSrcVideo.CreateEx(m_pDevice, srcDXGIFormat, params.pDX11Planes, width, height, Tex2D_DynamicShaderWrite);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::InitializeTexVP() : m_TexSrcVideo.CreateEx() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_srcWidth       = width;
	m_srcHeight      = height;
	m_srcParams      = params;
	m_srcDXGIFormat  = srcDXGIFormat;
	m_pCopyPlaneFn   = GetCopyPlaneFunction(params, VP_D3D11_SHADER);

	// set default ProcAmp ranges
	SetDefaultDXVA2ProcAmpRanges(m_DXVA2ProcAmpRanges);

	hr = UpdateConvertColorShader();

	SAFE_RELEASE(m_PSConvColorData.pVertexBuffer);
	EXECUTE_ASSERT(S_OK == CreateVertexBuffer(m_pDevice, &m_PSConvColorData.pVertexBuffer, m_srcWidth, m_srcHeight, m_srcRect, 0, false));

	DLog(L"CDX11VideoProcessor::InitializeTexVP() completed successfully");

	return S_OK;
}

void CDX11VideoProcessor::UpdatFrameProperties()
{
	m_srcPitch = m_srcWidth * m_srcParams.Packsize;
	m_srcLines = m_srcHeight * m_srcParams.PitchCoeff / 2;
}

BOOL CDX11VideoProcessor::GetAlignmentSize(const CMediaType& mt, SIZE& Size)
{
	if (VerifyMediaType(&mt)) {
		const auto& FmtParams = GetFmtConvParams(&mt);

		if (FmtParams.cformat == CF_RGB24) {
			Size.cx = ALIGN(Size.cx, 4);
		}
		else if (FmtParams.cformat == CF_RGB48 || FmtParams.cformat == CF_BGR48) {
			Size.cx = ALIGN(Size.cx, 2);
		}
		else if (FmtParams.cformat == CF_BGRA64 || FmtParams.cformat == CF_B64A) {
			// nothing
		}
		else {
			auto pBIH = GetBIHfromVIHs(&mt);
			if (!pBIH) {
				return FALSE;
			}

			auto biWidth = pBIH->biWidth;
			auto biHeight = labs(pBIH->biHeight);

			if (!m_Alignment.cx || m_Alignment.cformat != FmtParams.cformat
					|| m_Alignment.texture.desc.Width != biWidth || m_Alignment.texture.desc.Height != biHeight) {
				m_Alignment.texture.Release();
				m_Alignment.cformat = {};
				m_Alignment.cx = {};
			}

			if (!m_Alignment.texture.pTexture) {
				auto VP11Format = FmtParams.VP11Format;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					bool disableD3D11VP = false;
					switch (FmtParams.cformat) {
						case CF_NV12: disableD3D11VP = !m_VPFormats.bNV12;  break;
						case CF_P010:
						case CF_P016: disableD3D11VP = !m_VPFormats.bP01x;  break;
						case CF_YUY2: disableD3D11VP = !m_VPFormats.bYUY2;  break;
						default:      disableD3D11VP = !m_VPFormats.bOther; break;
					}
					if (disableD3D11VP) {
						VP11Format = DXGI_FORMAT_UNKNOWN;
					}
				}

				HRESULT hr = E_FAIL;
				if (VP11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.Create(m_pDevice, VP11Format, biWidth, biHeight, Tex2D_DynamicShaderWriteNoSRV);
				}
				if (FAILED(hr) && FmtParams.DX11Format != DXGI_FORMAT_UNKNOWN) {
					hr = m_Alignment.texture.CreateEx(m_pDevice, FmtParams.DX11Format, FmtParams.pDX11Planes, biWidth, biHeight, Tex2D_DynamicShaderWrite);
				}
				if (FAILED(hr)) {
					return FALSE;
				}

				UINT RowPitch = 0;
				D3D11_MAPPED_SUBRESOURCE mappedResource = {};
				if (SUCCEEDED(m_pDeviceContext->Map(m_Alignment.texture.pTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource))) {
					RowPitch = mappedResource.RowPitch;
					m_pDeviceContext->Unmap(m_Alignment.texture.pTexture, 0);
				}

				if (!RowPitch) {
					return FALSE;
				}

				m_Alignment.cformat = FmtParams.cformat;
				m_Alignment.cx = RowPitch / FmtParams.Packsize;
			}

			Size.cx = m_Alignment.cx;
		}

		if (FmtParams.cformat == CF_RGB24 || FmtParams.cformat == CF_XRGB32 || FmtParams.cformat == CF_ARGB32) {
			Size.cy = -abs(Size.cy); // only for biCompression == BI_RGB
		} else {
			Size.cy = abs(Size.cy);
		}

		return TRUE;

	}

	return FALSE;
}

HRESULT CDX11VideoProcessor::ProcessSample(IMediaSample* pSample)
{
	REFERENCE_TIME rtStart, rtEnd;
	if (FAILED(pSample->GetTime(&rtStart, &rtEnd))) {
		rtStart = m_pFilter->m_FrameStats.GeTimestamp();
	}
	const REFERENCE_TIME rtFrameDur = m_pFilter->m_FrameStats.GetAverageFrameDuration();
	rtEnd = rtStart + rtFrameDur;

	m_rtStart = rtStart;
	m_SampleCounter++;
	CRefTime rtClock(rtStart);

	HRESULT hr = CopySample(pSample);
	if (FAILED(hr)) {
		m_RenderStats.failed++;
		return hr;
	}

	// always Render(1) a frame after CopySample()
	hr = Render(1, rtStart);
	m_pFilter->m_DrawStats.Add(GetPreciseTick());
	if (m_pFilter->m_filterState == State_Running) {
		m_pFilter->StreamTime(rtClock);
	}

	m_RenderStats.syncoffset = rtClock - rtStart;

	int so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
	m_SyncDevs.Add(so - m_Syncs.Last());
#endif
	m_Syncs.Add(so);

	if (m_bDoubleFrames) {
		if (rtEnd < rtClock) {
			m_RenderStats.dropped2++;
			return S_FALSE; // skip frame
		}

		rtStart += rtFrameDur / 2;

		hr = Render(2, rtStart);
		m_pFilter->m_DrawStats.Add(GetPreciseTick());
		if (m_pFilter->m_filterState == State_Running) {
			m_pFilter->StreamTime(rtClock);
		}

		m_RenderStats.syncoffset = rtClock - rtStart;

		so = (int)std::clamp(m_RenderStats.syncoffset, -UNITS, UNITS);
#if SYNC_OFFSET_EX
		m_SyncDevs.Add(so - m_Syncs.Last());
#endif
		m_Syncs.Add(so);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::CopySample(IMediaSample* pSample)
{
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	uint64_t tick = GetPreciseTick();

	// Get frame type
	m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE; // Progressive
	m_bDoubleFrames = false;
	if (m_bInterlaced) {
		if (CComQIPtr<IMediaSample2> pMS2 = pSample) {
			AM_SAMPLE2_PROPERTIES props;
			if (SUCCEEDED(pMS2->GetProperties(sizeof(props), (BYTE*)&props))) {
				if ((props.dwTypeSpecificFlags & AM_VIDEO_FLAG_WEAVE) == 0) {
					if (props.dwTypeSpecificFlags & AM_VIDEO_FLAG_FIELD1FIRST) {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST; // Top-field first
					} else {
						m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST; // Bottom-field first
					}
					m_bDoubleFrames = m_iVPDeinterlacing && m_bDeintDouble && m_D3D11VP.IsReady() == 2;
				}
			}
		}
	}

	HRESULT hr = S_OK;
	m_FieldDrawn = 0;
	bool updateStats = false;

	m_hdr10 = {};
	if (CComQIPtr<IMediaSideData> pMediaSideData = pSample) {
		if (SourceIsHDR10orHLG()) {
			MediaSideDataHDR* hdr = nullptr;
			size_t size = 0;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDR, (const BYTE**)&hdr, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDR)) {
				const auto& primaries_x = hdr->display_primaries_x;
				const auto& primaries_y = hdr->display_primaries_y;
				if (primaries_x[0] > 0. && primaries_x[1] > 0. && primaries_x[2] > 0.
						&& primaries_y[0] > 0. && primaries_y[1] > 0. && primaries_y[2] > 0.
						&& hdr->white_point_x > 0. && hdr->white_point_y > 0.
						&& hdr->max_display_mastering_luminance > 0. && hdr->min_display_mastering_luminance > 0.) {
					m_hdr10.bValid = true;

					m_hdr10.hdr10.RedPrimary[0]   = static_cast<UINT16>(std::lround(primaries_x[2] * 50000.0));
					m_hdr10.hdr10.RedPrimary[1]   = static_cast<UINT16>(std::lround(primaries_y[2] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[0] = static_cast<UINT16>(std::lround(primaries_x[0] * 50000.0));
					m_hdr10.hdr10.GreenPrimary[1] = static_cast<UINT16>(std::lround(primaries_y[0] * 50000.0));
					m_hdr10.hdr10.BluePrimary[0]  = static_cast<UINT16>(std::lround(primaries_x[1] * 50000.0));
					m_hdr10.hdr10.BluePrimary[1]  = static_cast<UINT16>(std::lround(primaries_y[1] * 50000.0));
					m_hdr10.hdr10.WhitePoint[0]   = static_cast<UINT16>(std::lround(hdr->white_point_x * 50000.0));
					m_hdr10.hdr10.WhitePoint[1]   = static_cast<UINT16>(std::lround(hdr->white_point_y * 50000.0));

					m_hdr10.hdr10.MaxMasteringLuminance = static_cast<UINT>(std::lround(hdr->max_display_mastering_luminance));
					m_hdr10.hdr10.MinMasteringLuminance = static_cast<UINT>(std::lround(hdr->min_display_mastering_luminance * 10000.0));
				}
			}

			MediaSideDataHDRContentLightLevel* hdrCLL = nullptr;
			size = 0;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataHDRContentLightLevel, (const BYTE**)&hdrCLL, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataHDRContentLightLevel)) {
				m_hdr10.hdr10.MaxContentLightLevel      = hdrCLL->MaxCLL;
				m_hdr10.hdr10.MaxFrameAverageLightLevel = hdrCLL->MaxFALL;
			}
			if (m_bSdrToneMapping && GetSdrToneMappingPeak() != m_fLastSdrPeak) {
				SetShaderLuminanceParams(); // the curve is built from this
			}
		}

		size_t size = 0;
		MediaSideData3DOffset* offset = nullptr;
		hr = pMediaSideData->GetSideData(IID_MediaSideData3DOffset, (const BYTE**)&offset, &size);
		if (SUCCEEDED(hr) && size == sizeof(MediaSideData3DOffset) && offset->offset_count > 0 && offset->offset[0]) {
			m_nStereoSubtitlesOffsetInPixels = offset->offset[0];
		}

		if (m_srcParams.CSType == CS_YUV && (m_bHdrPreferDoVi || !SourceIsHDR10orHLG())) {
			MediaSideDataDOVIMetadata* pDOVIMetadata = nullptr;
			hr = pMediaSideData->GetSideData(IID_MediaSideDataDOVIMetadataV2, (const BYTE**)&pDOVIMetadata, &size);
			if (SUCCEEDED(hr) && size == sizeof(MediaSideDataDOVIMetadata) && CheckDoviMetadata(pDOVIMetadata, 1)) {
				const bool bYCCtoRGBChanged = !m_PSConvColorData.bEnable ||
					(memcmp(
						&m_Dovi.msd.ColorMetadata.ycc_to_rgb_matrix,
						&pDOVIMetadata->ColorMetadata.ycc_to_rgb_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_matrix) + sizeof(MediaSideDataDOVIMetadata::ColorMetadata.ycc_to_rgb_offset)
					) != 0);
				const bool bRGBtoLMSChanged =
					(memcmp(
						&m_Dovi.msd.ColorMetadata.rgb_to_lms_matrix,
						&pDOVIMetadata->ColorMetadata.rgb_to_lms_matrix,
						sizeof(MediaSideDataDOVIMetadata::ColorMetadata.rgb_to_lms_matrix)
					) != 0);
				const bool bMappingCurvesChanged = !m_pDoviCurvesConstantBuffer ||
					(memcmp(
						&m_Dovi.msd.Mapping.curves,
						&pDOVIMetadata->Mapping.curves,
						sizeof(MediaSideDataDOVIMetadata::Mapping.curves)
					) != 0);

				const bool bMasteringLuminanceChanged = m_Dovi.msd.ColorMetadata.source_max_pq != pDOVIMetadata->ColorMetadata.source_max_pq
					|| m_Dovi.msd.ColorMetadata.source_min_pq != pDOVIMetadata->ColorMetadata.source_min_pq;

				bool bMMRChanged = false;
				if (bMappingCurvesChanged) {
					bool has_mmr = false;
					for (const auto& curve : pDOVIMetadata->Mapping.curves) {
						for (uint8_t i = 0; i < (curve.num_pivots - 1); i++) {
							if (curve.mapping_idc[i] == 1) {
								has_mmr = true;
								break;
							}
						}
					}
					if (m_Dovi.bHasMMR != has_mmr) {
						m_Dovi.bHasMMR = has_mmr;
						m_pDoviCurvesConstantBuffer.Release();
						bMMRChanged = true;
					}
				}

				memcpy(&m_Dovi.msd, pDOVIMetadata, size);
				const bool doviStateChanged = !m_Dovi.bValid;
				m_Dovi.bValid = true;

				// based on libplacebo source code
				constexpr float
					PQ_M1 = 2610.f / (4096.f * 4.f),
					PQ_M2 = 2523.f / 4096.f * 128.f,
					PQ_C1 = 3424.f / 4096.f,
					PQ_C2 = 2413.f / 4096.f * 32.f,
					PQ_C3 = 2392.f / 4096.f * 32.f;

				auto PqToLinearNits = [](float x) {
					x = std::clamp(x, 0.0f, 1.0f);
					x = powf(x, 1.0f / PQ_M2);
					x = fmaxf(x - PQ_C1, 0.0f) / fmaxf(PQ_C2 - PQ_C3 * x, 1e-6f);
					x = powf(fmaxf(x, 0.0f), 1.0f / PQ_M1);
					return x * 10000.0f;
				};
				auto LinearNitsToPq = [](float y) {
					y /= 10000.0f;
					y = fmaxf(y, 0.0f);
					y = powf(y, PQ_M1);
					y = (PQ_C1 + PQ_C2 * y) / (1.0f + PQ_C3 * y);
					return powf(y, PQ_M2);
				};

				// Level 1 + 3 (reset L1 each frame so absent metadata never stays stale)
				m_DoviExtensionMetadata.L1 = {};
				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 1) {
						auto& Level1 = pDOVIMetadata->Extensions[i].Level1;

						int min_pq = Level1.min_pq;
						int max_pq = Level1.max_pq;
						int avg_pq = Level1.avg_pq;

						for (uint32_t k = 0; k < LAV_DOVI_MAX_EXTENSIONS; ++k) {
							if (pDOVIMetadata->Extensions[k].level == 3) {
								auto& Level3 = pDOVIMetadata->Extensions[k].Level3;

								min_pq += static_cast<int>(Level3.min_pq_offset) - 2048;
								max_pq += static_cast<int>(Level3.max_pq_offset) - 2048;
								avg_pq += static_cast<int>(Level3.avg_pq_offset) - 2048;

								break;
							}
						}

						min_pq = std::clamp(min_pq, 0, 4095);
						max_pq = std::clamp(max_pq, 0, 4095);
						avg_pq = std::clamp(avg_pq, 0, 4095);

						m_DoviExtensionMetadata.L1.present = true;
						m_DoviExtensionMetadata.L1.min_pq = static_cast<uint16_t>(std::clamp(std::lround(PqToLinearNits(min_pq / 4095.f)), 0L, 10000L));
						m_DoviExtensionMetadata.L1.max_pq = static_cast<uint16_t>(std::clamp(std::lround(PqToLinearNits(max_pq / 4095.f)), 0L, 10000L));
						m_DoviExtensionMetadata.L1.avg_pq = static_cast<uint16_t>(std::clamp(std::lround(PqToLinearNits(avg_pq / 4095.f)), 0L, 10000L));

						break;
					}
				}
				if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
					if (m_DoviExtensionMetadata.L1 != m_DoviExtensionMetadata.L1Cached ||
						m_DoviExtensionMetadata.L1.present != m_DoviExtensionMetadata.L1Cached.present) {
						m_DoviExtensionMetadata.L1Cached = m_DoviExtensionMetadata.L1;
						UpdateStatsStatic();
					}
				}

				// Level 2 (reset L2 each frame so absent trims never stay stale)
				m_DoviExtensionMetadata.L2 = {};
				float display_pq = LinearNitsToPq(EffectiveHdrMaxNits());
				int lower_index = -1, upper_index = -1;
				float closest_lower_dist = 2.0f, closest_upper_dist = 2.0f;
				bool level2Present = false;
				uint16_t max_target_max_pq = std::numeric_limits<uint16_t>::max();

				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 2) {
						level2Present = true;

						auto& Level2 = pDOVIMetadata->Extensions[i].Level2;

						if (!IsHdrPassthroughActive()) {
							if (Level2.target_max_pq < max_target_max_pq) {
								max_target_max_pq = Level2.target_max_pq;
								upper_index = i;
							}
						} else {
							float target_pq = std::clamp(Level2.target_max_pq / 4095.0f, 0.0f, 1.0f);
							if (target_pq <= display_pq) {
								float dist = display_pq - target_pq;
								if (dist < closest_lower_dist) {
									closest_lower_dist = dist;
									lower_index = i;
								}
							} else {
								float dist = target_pq - display_pq;
								if (dist < closest_upper_dist) {
									closest_upper_dist = dist;
									upper_index = i;
								}
							}
						}
					}
				}

				if (level2Present) {
					float t_slope = 2048.0f, t_offset = 2048.0f, t_power = 2048.0f;
					float t_chroma = 2048.0f, t_sat = 2048.0f;

					// SCENARIO A: Display is BETWEEN two targets
					if (lower_index != -1 && upper_index != -1) {
						float lower_pq = std::clamp(pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f, 0.0f, 1.0f);
						float upper_pq = std::clamp(pDOVIMetadata->Extensions[upper_index].Level2.target_max_pq / 4095.0f, 0.0f, 1.0f);

						float weight = (upper_pq != lower_pq) ? (display_pq - lower_pq) / (upper_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_slope),
											weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_offset),
												weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_power),
											weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight),
												static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight),
												weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain),
											static_cast<float>(pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain),
											weight);
					}
					// SCENARIO B: Display is BRIGHTER than all targets (Interpolate towards Master/Neutral)
					else if (lower_index != -1 && upper_index == -1) {
						float master_pq = std::clamp(pDOVIMetadata->ColorMetadata.source_max_pq / 4095.0f, 0.0f, 1.0f);

						float lower_pq = std::clamp(pDOVIMetadata->Extensions[lower_index].Level2.target_max_pq / 4095.0f, 0.0f, 1.0f);
						float weight = (master_pq > lower_pq) ? (display_pq - lower_pq) / (master_pq - lower_pq) : 0.0f;
						weight = std::clamp(weight, 0.0f, 1.0f);

						t_slope = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_slope), 2048.0f, weight);
						t_offset = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_offset), 2048.0f, weight);
						t_power = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_power), 2048.0f, weight);
						t_chroma = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_chroma_weight), 2048.0f, weight);
						t_sat = std::lerp(static_cast<float>(pDOVIMetadata->Extensions[lower_index].Level2.trim_saturation_gain), 2048.0f, weight);
					}
					// SCENARIO C: Display is DIMMER than all targets (Clamp to the lowest available target)
					else if (lower_index == -1 && upper_index != -1) {
						t_slope = pDOVIMetadata->Extensions[upper_index].Level2.trim_slope;
						t_offset = pDOVIMetadata->Extensions[upper_index].Level2.trim_offset;
						t_power = pDOVIMetadata->Extensions[upper_index].Level2.trim_power;
						t_chroma = pDOVIMetadata->Extensions[upper_index].Level2.trim_chroma_weight;
						t_sat = pDOVIMetadata->Extensions[upper_index].Level2.trim_saturation_gain;
					}

					// Final normalization to floating point coefficients
					m_DoviExtensionMetadata.L2.present = true;
					m_DoviExtensionMetadata.L2.trim_slope = t_slope / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_offset = t_offset / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_power = t_power / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_saturation_gain = t_sat / 4096.0f;
					m_DoviExtensionMetadata.L2.trim_chroma_weight = t_chroma / 4096.0f;
				}

				m_DoviExtensionMetadata.L5 = {};
				for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
					if (pDOVIMetadata->Extensions[i].level == 5) {
						const auto& Level5 = pDOVIMetadata->Extensions[i].Level5;
						m_DoviExtensionMetadata.L5.left_offset   = Level5.left_offset;
						m_DoviExtensionMetadata.L5.right_offset  = Level5.right_offset;
						m_DoviExtensionMetadata.L5.top_offset    = Level5.top_offset;
						m_DoviExtensionMetadata.L5.bottom_offset = Level5.bottom_offset;
						m_DoviExtensionMetadata.L5.present       = true;
						break;
					}
				}

				if (bMasteringLuminanceChanged) {
					m_DoviMaxMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_max_pq / 4095.f));
					m_DoviMinMasteringLuminance = static_cast<UINT>(PqToLinearNits(m_Dovi.msd.ColorMetadata.source_min_pq / 4095.f) * 10000.0f);
					m_DoviMaxContentLightLevel = 0;
					m_DoviMaxFrameAverageLightLevel = 0;

					for (uint32_t i = 0; i < LAV_DOVI_MAX_EXTENSIONS; ++i) {
						if (pDOVIMetadata->Extensions[i].level == 6) {
							auto& Level6 = pDOVIMetadata->Extensions[i].Level6;

							m_DoviMaxMasteringLuminance = Level6.max_luminance;
							m_DoviMinMasteringLuminance = Level6.min_luminance;
							m_DoviMaxContentLightLevel = Level6.max_cll;
							m_DoviMaxFrameAverageLightLevel = Level6.max_fall;

							break;
						}
					}
				}

				if (m_bSdrToneMapping && (doviStateChanged || bMasteringLuminanceChanged)) {
					SetShaderLuminanceParams(); // the curve is built from the levels in the RPU
				}

				bool reinitDone = false;
				if (doviStateChanged && !SourceIsHDR10orHLG()) {
					ReleaseSwapChain();
					Init(m_hWnd, false);

					m_srcVideoTransferFunction = 0;
					InitMediaType(&m_pFilter->m_inputMT);
					reinitDone = true;
				}
				else if (m_D3D11VP.IsReady()) {
					InitMediaType(&m_pFilter->m_inputMT);
					reinitDone = true;
				}
				else if (doviStateChanged) {
					UpdateStatsStatic();
				}

				if (reinitDone) {
					SetDolbyVisionDynamicParams();
					if (m_Dovi.bHasMMR) {
						hr = SetShaderDoviCurves();
					} else {
						hr = SetShaderDoviCurvesPoly();
					}
				}
				else {
					SetDolbyVisionDynamicParams();
					if (bYCCtoRGBChanged || doviStateChanged) {
						DLog(L"CDX11VideoProcessor::CopySample() : DoVi ycc_to_rgb_matrix is changed");
						SetShaderConvertColorParams();
					}
					if (bRGBtoLMSChanged || bMMRChanged || doviStateChanged) {
						DLogIf(bRGBtoLMSChanged, L"CDX11VideoProcessor::CopySample() : DoVi rgb_to_lms_matrix is changed");
						DLogIf(bMMRChanged, L"CDX11VideoProcessor::CopySample() : DoVi has_mmr is changed");
						UpdateConvertColorShader();
					}
					if (bMappingCurvesChanged || doviStateChanged) {
						if (m_Dovi.bHasMMR) {
							hr = SetShaderDoviCurves();
						} else {
							hr = SetShaderDoviCurvesPoly();
						}
					}
				}
			}
		}
	}

	if (CComQIPtr<IMediaSampleD3D11> pMSD3D11 = pSample) {
		if (m_iSrcFromGPU != 11) {
			m_iSrcFromGPU = 11;
			updateStats = true;
		}

		CComQIPtr<ID3D11Texture2D> pD3D11Texture2D;
		UINT ArraySlice = 0;
		hr = pMSD3D11->GetD3D11Texture(0, &pD3D11Texture2D, &ArraySlice);
		if (FAILED(hr)) {
			DLog(L"CDX11VideoProcessor::CopySample() : GetD3D11Texture() failed with error {}", HR2Str(hr));
			return hr;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		pD3D11Texture2D->GetDesc(&desc);
		if (desc.Format != m_srcDXGIFormat) {
			return E_UNEXPECTED;
		}

#if 0 // fix for issue #16. disable reinitialization code.
		if (desc.Width != m_srcWidth || desc.Height != m_srcHeight) {
			if (m_D3D11VP.IsReady()) {
				hr = InitializeD3D11VP(m_srcParams, desc.Width, desc.Height);
			} else {
				hr = InitializeTexVP(m_srcParams, desc.Width, desc.Height);
			}
			if (FAILED(hr)) {
				return hr;
			}
			UpdatFrameProperties();
			updateStats = true;
		}
#endif

		if (m_D3D11VP.IsReady()) {
			m_D3D11VP.SetInputVideoData(pD3D11Texture2D, pSample, ArraySlice, m_SampleFormat);
		} else {
			// here should be used CopySubresourceRegion instead of CopyResource
			D3D11_BOX srcBox = { 0, 0, 0, m_srcWidth, m_srcHeight, 1 };
			m_pDeviceContext->CopySubresourceRegion(m_TexSrcVideo.pTexture, 0, 0, 0, 0, pD3D11Texture2D, ArraySlice, &srcBox);
		}
	}
	else {
		if (m_iSrcFromGPU != 0) {
			m_iSrcFromGPU = 0;
			updateStats = true;
		}

		BYTE* data = nullptr;
		const int size = pSample->GetActualDataLength();
		if (size >= abs(m_srcPitch) * (int)m_srcLines && S_OK == pSample->GetPointer(&data)) {
			// do not use UpdateSubresource for D3D11 VP here
			// because it can cause green screens and freezes on some configurations
			hr = MemCopyToTexSrcVideo(data, m_srcPitch);
			if (m_D3D11VP.IsReady()) {
				// ID3D11VideoProcessor does not use textures with D3D11_CPU_ACCESS_WRITE flag
				m_pDeviceContext->CopyResource(m_D3D11VP.GetNextInputTexture(m_SampleFormat), m_TexSrcVideo.pTexture);
			}
		}
	}

	if (updateStats) {
		UpdateStatsStatic();
	}

	m_RenderStats.copyticks = GetPreciseTick() - tick;

	return hr;
}

HRESULT CDX11VideoProcessor::Render(int field, const REFERENCE_TIME frameStartTime)
{
	CheckPointer(m_TexSrcVideo.pTexture, E_FAIL);
	CheckPointer(m_pDXGISwapChain1, E_FAIL);

	if (field) {
		m_FieldDrawn = field;
	}

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::Render() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	uint64_t tick1 = GetPreciseTick();

	if (!m_windowRect.IsRectEmpty()) {
		// fill the BackBuffer with black
		ID3D11RenderTargetView* pRenderTargetView;
		if (S_OK == m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView)) {
			const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
			pRenderTargetView->Release();
		}
	}

	if (m_pDXGISwapChain4) {
		if (m_Dovi.bValid) {
			if (!m_hdr10.bValid && m_lastHdr10.bValid) {
				m_hdr10.bValid = true;
				m_hdr10.hdr10 = m_lastHdr10.hdr10;
			}

			if (m_hdr10.bValid) {
				if (m_DoviMaxMasteringLuminance > m_hdr10.hdr10.MaxMasteringLuminance) {
					m_hdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance;
				}
				if (m_DoviMinMasteringLuminance && m_DoviMinMasteringLuminance != m_hdr10.hdr10.MinMasteringLuminance) {
					m_hdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance;
				}
				if (m_DoviMaxContentLightLevel && m_DoviMaxContentLightLevel != m_hdr10.hdr10.MaxContentLightLevel) {
					m_hdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
				}
				if (m_DoviMaxFrameAverageLightLevel && m_DoviMaxFrameAverageLightLevel != m_hdr10.hdr10.MaxFrameAverageLightLevel) {
					m_hdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
				}
			}
		}

		const DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		if (m_currentSwapChainColorSpace != colorSpace) {
			UINT colorSpaceSupport = 0;
			if (SUCCEEDED(m_pDXGISwapChain4->CheckColorSpaceSupport(colorSpace, &colorSpaceSupport))
					&& (colorSpaceSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) == DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
				hr = m_pDXGISwapChain4->SetColorSpace1(colorSpace);
				DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetColorSpace1() failed with error {}", HR2Str(hr));
				if (SUCCEEDED(hr)) {
					m_currentSwapChainColorSpace = colorSpace;

					if (!m_bVPUseRTXVideoHDR) {
						if (m_hdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
							}

							m_lastHdr10 = m_hdr10;
							UpdateStatsStatic();
						} else if (m_lastHdr10.bValid) {
							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(lastHdr) failed with error {}", HR2Str(hr));
							}
						} else {
							m_lastHdr10.bValid = true;

							m_lastHdr10.hdr10.RedPrimary[0] = 34000; // Display P3 primaries
							m_lastHdr10.hdr10.RedPrimary[1] = 16000;
							m_lastHdr10.hdr10.GreenPrimary[0] = 13250;
							m_lastHdr10.hdr10.GreenPrimary[1] = 34500;
							m_lastHdr10.hdr10.BluePrimary[0] = 7500;
							m_lastHdr10.hdr10.BluePrimary[1] = 3000;
							m_lastHdr10.hdr10.WhitePoint[0] = 15635;
							m_lastHdr10.hdr10.WhitePoint[1] = 16450;
							m_lastHdr10.hdr10.MaxMasteringLuminance = m_DoviMaxMasteringLuminance ? m_DoviMaxMasteringLuminance : 1000; // 1000 nits
							m_lastHdr10.hdr10.MinMasteringLuminance = m_DoviMinMasteringLuminance ? m_DoviMinMasteringLuminance : 50;   // 0.005 nits
							if (m_DoviMaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_DoviMaxContentLightLevel;
							}
							if (m_DoviMaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_DoviMaxFrameAverageLightLevel;
							}
							if (!m_lastHdr10.hdr10.MaxContentLightLevel && m_hdr10.hdr10.MaxContentLightLevel) {
								m_lastHdr10.hdr10.MaxContentLightLevel = m_hdr10.hdr10.MaxContentLightLevel;
							}
							if (!m_lastHdr10.hdr10.MaxFrameAverageLightLevel && m_hdr10.hdr10.MaxFrameAverageLightLevel) {
								m_lastHdr10.hdr10.MaxFrameAverageLightLevel = m_hdr10.hdr10.MaxFrameAverageLightLevel;
							}

							if (m_bHdrPassthrough) {
								hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_lastHdr10.hdr10);
								DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(Display P3 standard) failed with error {}", HR2Str(hr));
							}

							UpdateStatsStatic();
						}
					}
				}
			}
		} else if (m_currentSwapChainColorSpace == colorSpace && m_hdr10.bValid) {
			if (memcmp(&m_hdr10.hdr10, &m_lastHdr10.hdr10, sizeof(m_hdr10.hdr10)) != 0) {
				if (m_bHdrPassthrough) {
					hr = m_pDXGISwapChain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(DXGI_HDR_METADATA_HDR10), &m_hdr10.hdr10);
					DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : SetHDRMetaData(hdr) failed with error {}", HR2Str(hr));
				}

				m_lastHdr10 = m_hdr10;
				UpdateStatsStatic();
			}
		}

		if (m_bHdrLocalToneMapping && m_currentSwapChainColorSpace == colorSpace) {
			if (m_DoviExtensionMetadata.L1.present) {
				SetHDR10ShaderParams(m_DoviExtensionMetadata.L1.min_pq, m_DoviExtensionMetadata.L1.max_pq,
									 m_DoviExtensionMetadata.L1.max_pq, m_DoviExtensionMetadata.L1.avg_pq,
									 static_cast<float>(EffectiveHdrMaxNits()), HdrLocalToneMappingType());
			} else if (m_lastHdr10.bValid) {
				SetHDR10ShaderParams(static_cast<float>(m_lastHdr10.hdr10.MinMasteringLuminance) / 10000.0f,
									 static_cast<float>(m_lastHdr10.hdr10.MaxMasteringLuminance),
									 static_cast<float>(m_lastHdr10.hdr10.MaxContentLightLevel),
									 static_cast<float>(m_lastHdr10.hdr10.MaxFrameAverageLightLevel),
									 static_cast<float>(EffectiveHdrMaxNits()), m_iHdrLocalToneMappingType);
			}
		}
	}

	if (!m_renderRect.IsRectEmpty()) {
		hr = Process(pBackBuffer, m_srcRect, m_videoRect, m_FieldDrawn == 2);
		// after the normal pass: it updates the fade detector and the HDR measurement, the second pass only reads them
		if (SUCCEEDED(hr) && m_fAbSplitX > 0.0f && m_fAbSplitX < 1.0f) {
			RenderAbOriginal(pBackBuffer);
		}
	}

	if (!m_pPSHalfOUtoInterlace) {
		DrawSubtitles(pBackBuffer);
	}

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

#if 0
	{ // Tearing test (very non-optimal implementation, use only for tests)
		static int nTearingPos = 0;

		ID3D11RenderTargetView* pRenderTargetView;
		if (S_OK == m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView)) {
			CD3D11Rectangle d3d11rect;
			HRESULT hr2 = d3d11rect.InitDeviceObjects(m_pDevice, m_pDeviceContext);

			const SIZE szWindow = m_windowRect.Size();
			RECT rcTearing;

			rcTearing.left = nTearingPos;
			rcTearing.top = 0;
			rcTearing.right = rcTearing.left + 4;
			rcTearing.bottom = szWindow.cy;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			rcTearing.left = (rcTearing.right + 15) % szWindow.cx;
			rcTearing.right = rcTearing.left + 4;
			hr2 = d3d11rect.Set(rcTearing, szWindow, D3DCOLOR_XRGB(255, 0, 0));
			hr2 = d3d11rect.Draw(pRenderTargetView, szWindow);

			pRenderTargetView->Release();
			d3d11rect.InvalidateDeviceObjects();

			nTearingPos = (nTearingPos + 7) % szWindow.cx;
		}
	}
#endif

	uint64_t tick3 = GetPreciseTick();
	m_RenderStats.paintticks = tick3 - tick1;

	if (m_bVBlankBeforePresent && m_pDXGIOutput) {
		hr = m_pDXGIOutput->WaitForVBlank();
		DLogIf(FAILED(hr), L"WaitForVBlank failed with error {}", HR2Str(hr));
	}

	if (m_bAdjustPresentTime) {
		SyncFrameToStreamTime(frameStartTime);
	}

	g_bPresent = true;
	hr = m_pDXGISwapChain1->Present(1, 0);
	g_bPresent = false;
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Render() : Present() failed with error {}", HR2Str(hr));

	m_RenderStats.presentticks = GetPreciseTick() - tick3;

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

// Left of the split: no saturation change, debanding, sharpen, grain, LUT, anti-ringing
// or linear/sigmoid scaling. The scaler kernel and the video processor stay the same.
void CDX11VideoProcessor::RenderAbOriginal(ID3D11Texture2D* pBackBuffer)
{
	D3D11_TEXTURE2D_DESC desc;
	pBackBuffer->GetDesc(&desc);
	if (FAILED(m_TexAbOriginal.CheckCreate(m_pDevice, desc.Format, desc.Width, desc.Height, Tex2D_DefaultShaderRTarget))) {
		return;
	}
	CComPtr<ID3D11RenderTargetView> pView;
	if (FAILED(m_pDevice->CreateRenderTargetView(m_TexAbOriginal.pTexture, nullptr, &pView))) {
		return;
	}
	const FLOAT black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	m_pDeviceContext->ClearRenderTargetView(pView, black);

	const auto saturation = m_DXVA2ProcAmpValues.Saturation;
	const bool changeSaturation = saturation.ll != m_DXVA2ProcAmpRanges[3].DefaultValue.ll;
	auto applySaturation = [this]() {
		if (m_D3D11VP.IsReady()) {
			m_D3D11VP.SetProcAmpValues(&m_DXVA2ProcAmpValues);
		} else {
			SetShaderConvertColorParams();
		}
	};

	const bool prevDitherUsed = m_bDitherUsed;
	m_bAbBypass = true;
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = m_DXVA2ProcAmpRanges[3].DefaultValue;
		applySaturation();
	}
	const HRESULT hr = Process(m_TexAbOriginal.pTexture, m_srcRect, m_videoRect, m_FieldDrawn == 2);
	if (changeSaturation) {
		m_DXVA2ProcAmpValues.Saturation = saturation;
		applySaturation();
	}
	m_bAbBypass = false;
	m_bDitherUsed = prevDitherUsed;
	if (FAILED(hr)) {
		return;
	}

	const LONG split = std::clamp<LONG>(m_videoRect.left + std::lround(m_videoRect.Width() * m_fAbSplitX), 0, desc.Width);
	if (split > 0) {
		const D3D11_BOX box = { 0, 0, 0, static_cast<UINT>(split), desc.Height, 1 };
		m_pDeviceContext->CopySubresourceRegion(pBackBuffer, 0, 0, 0, 0, m_TexAbOriginal.pTexture, 0, &box);
	}

	CComPtr<ID3D11RenderTargetView> pBackView;
	if (SUCCEEDED(m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pBackView))) {
		const BYTE v = (m_currentSwapChainColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) ? 148 : 255; // PQ ~190 nits
		const RECT rect = { std::max<LONG>(split - 1, 0), std::max<LONG>(m_videoRect.top, 0),
			std::min<LONG>(split + 1, static_cast<LONG>(desc.Width)),
			std::min<LONG>(m_videoRect.bottom, static_cast<LONG>(desc.Height)) };
		if (rect.left < rect.right && rect.top < rect.bottom) {
			const SIZE rtSize = { static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height) };
			m_Rect3D.Set(rect, rtSize, D3DCOLOR_XRGB(v, v, v));
			m_Rect3D.Draw(pBackView, rtSize);
		}
	}
}

HRESULT CDX11VideoProcessor::FillBlack()
{
	CheckPointer(m_pDXGISwapChain1, E_ABORT);

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : GetBuffer() failed with error {}", HR2Str(hr));
		return hr;
	}

	ID3D11RenderTargetView* pRenderTargetView;
	hr = m_pDevice->CreateRenderTargetView(pBackBuffer, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FillBlack() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	const FLOAT ClearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	m_pDeviceContext->ClearRenderTargetView(pRenderTargetView, ClearColor);
	pRenderTargetView->Release();

	if (m_bShowStats) {
		hr = DrawStats(pBackBuffer);
	}

	if (m_bAlphaBitmapEnable) {
		D3D11_TEXTURE2D_DESC desc;
		pBackBuffer->GetDesc(&desc);
		D3D11_VIEWPORT VP = {
			m_AlphaBitmapNRectDest.left * desc.Width,
			m_AlphaBitmapNRectDest.top * desc.Height,
			(m_AlphaBitmapNRectDest.right - m_AlphaBitmapNRectDest.left) * desc.Width,
			(m_AlphaBitmapNRectDest.bottom - m_AlphaBitmapNRectDest.top) * desc.Height,
			0.0f,
			1.0f
		};
		hr = AlphaBlt(m_TexAlphaBitmap.pShaderResource, pBackBuffer,
			m_pAlphaBitmapVertex, &VP,
			m_pSamplerLinear);
	}

	g_bPresent = true;
	hr = m_pDXGISwapChain1->Present(1, 0);
	g_bPresent = false;
	DLogIf(FAILED(hr), L"CDX11VideoProcessor::FillBlack() : Present() failed with error {}", HR2Str(hr));

	if (hr == DXGI_ERROR_INVALID_CALL && m_pFilter->m_bIsD3DFullscreen) {
		InitSwapChain(false);
	}

	return hr;
}

void CDX11VideoProcessor::UpdateTexures()
{
	if (!m_srcWidth || !m_srcHeight) {
		return;
	}

	// TODO: try making w and h a multiple of 128.
	HRESULT hr = S_OK;

	if (m_D3D11VP.IsReady()) {
		UINT rotW = m_srcRectWidth, rotH = m_srcRectHeight;
		if (m_iRotation == 90 || m_iRotation == 270) {
			std::swap(rotW, rotH);
		}
		if (EffectiveVPScaling()) {
			CSize texsize = m_videoRect.Size();
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, texsize.cx, texsize.cy, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, rotW, rotH, Tex2D_DefaultShaderRTarget);
			}
		} else {
			hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_D3D11OutputFmt, rotW, rotH, Tex2D_DefaultShaderRTarget);
		}
	}
	else {
		hr = m_TexConvertOutput.CheckCreate(m_pDevice, m_InternalTexFmt, m_srcRectWidth, m_srcRectHeight, Tex2D_DefaultShaderRTarget);
	}
}

void CDX11VideoProcessor::UpdateDisplayLut()
{
	const bool wanted = m_bAutoProfile && m_pDevice && IsLut3DAllowed() && !m_pLut3DSRV && AllowSdrPostFx();
	const bool useIcc = wanted && m_ResolvedProfile.useIccLut;
	const bool mapGamut = wanted && m_ResolvedProfile.colorMgmt == AutoProfile::ColorMgmtMode::WideGamutOklab;
	const float gamma = (wanted && m_ResolvedProfile.targetGamma == AutoProfile::TargetGamma::Bt1886) ? 2.4f : 2.2f;
	const bool needed = useIcc || mapGamut || gamma != 2.2f;
	const double blackRatio = (gamma != 2.2f && m_DisplayProfile.maxLuminanceNits > 0.0f)
		? std::max(0.0f, m_DisplayProfile.minLuminanceNits) / m_DisplayProfile.maxLuminanceNits : 0.0;

	const auto& p = m_DisplayProfile.primaries;
	const std::wstring key = needed
		? std::format(L"{}|{}|{}|{}|{} {} {} {} {} {} {} {}", useIcc ? m_sDisplayIccPath : L"", mapGamut, gamma, blackRatio,
			p.rx, p.ry, p.gx, p.gy, p.bx, p.by, p.wx, p.wy)
		: std::wstring();
	if (key == m_sDisplayLutKey) {
		return;
	}
	m_sDisplayLutKey = key;
	m_pDisplayLutSRV.Release();
	m_pDisplayLut.Release();
	m_strDisplayLut = nullptr;
	if (!needed) {
		return;
	}

	std::vector<float> data;
	const bool fallbackMapGamut = mapGamut || (useIcc && AutoProfile::IsWideGamutPrimaries(p));
	DisplayLut::IccResult iccRes = DisplayLut::IccResult::Failed;
	if (useIcc) {
		iccRes = DisplayLut::BuildFromIccEx(m_sDisplayIccPath, gamma, data, blackRatio);
		if (iccRes == DisplayLut::IccResult::Built) {
			m_strDisplayLut = gamma != 2.2f ? L"ICC profile, BT.1886" : L"ICC profile";
		}
	}
	if (iccRes == DisplayLut::IccResult::Failed
			&& (fallbackMapGamut || gamma != 2.2f)
			&& DisplayLut::BuildFromPrimaries(p, fallbackMapGamut, gamma, data, blackRatio)) {
		m_strDisplayLut = !fallbackMapGamut ? L"BT.1886" : gamma != 2.2f ? L"display gamut, BT.1886" : L"display gamut";
	}
	else if (iccRes != DisplayLut::IccResult::Built) {
		return;
	}

	D3D11_TEXTURE3D_DESC desc = {};
	desc.Width = desc.Height = desc.Depth = DisplayLut::SIZE;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init = {};
	init.pSysMem = data.data();
	init.SysMemPitch = DisplayLut::SIZE * sizeof(float) * 4;
	init.SysMemSlicePitch = init.SysMemPitch * DisplayLut::SIZE;
	if (FAILED(m_pDevice->CreateTexture3D(&desc, &init, &m_pDisplayLut))
			|| FAILED(m_pDevice->CreateShaderResourceView(m_pDisplayLut, nullptr, &m_pDisplayLutSRV))) {
		m_pDisplayLutSRV.Release();
		m_pDisplayLut.Release();
		m_strDisplayLut = nullptr;
	}
}

void CDX11VideoProcessor::UpdatePostScaleTexures()
{
	UpdateDisplayLut();

	const bool dstIs8Bit = (m_SwapChainFmt == DXGI_FORMAT_B8G8R8A8_UNORM || m_SwapChainFmt == DXGI_FORMAT_B8G8R8X8_UNORM);
	const bool needDither =
		(dstIs8Bit && m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM
		|| m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM && m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);

	m_bFinalPass = ((m_bUseDither && needDither && m_TexDither.pTexture) || HasFinalPassEffects());
	if (m_bFinalPass) {
		m_pPSFinalPass.Release();
		m_bFinalPass = SUCCEEDED(CreatePShaderFromResource(
			&m_pPSFinalPass,
			(m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? IDF_PS_11_FINAL_PASS_10 : IDF_PS_11_FINAL_PASS
		));
	}

	const UINT numPostScaleSteps = GetPostScaleSteps();
	HRESULT hr = m_TexsPostScale.CheckCreate(m_pDevice, m_InternalTexFmt, m_windowRect.Width(), m_windowRect.Height(), numPostScaleSteps);
	//UpdateStatsPostProc();
}

void CDX11VideoProcessor::ReleaseLut3D()
{
	m_pLut3DSRV.Release();
	m_pLut3D.Release();
	m_uLut3DSize = 0;
	m_sLoadedLut3DPath.clear();
}

HRESULT CDX11VideoProcessor::LoadLut3DFile(const std::wstring& path)
{
	if (path.empty()) {
		ReleaseLut3D();
		return S_FALSE;
	}
	if (!m_pDevice) {
		return E_POINTER;
	}
	if (m_pLut3DSRV && m_sLoadedLut3DPath == path) {
		return S_OK;
	}

	ReleaseLut3D();

	std::ifstream file(path, std::ios::binary | std::ios::ate);
	if (!file) {
		return E_FAIL;
	}
	const auto fileSize = file.tellg();
	if (fileSize <= 0 || fileSize > 64 * 1024 * 1024) {
		return E_INVALIDARG;
	}
	std::string text(static_cast<size_t>(fileSize), '\0');
	file.seekg(0, std::ios::beg);
	if (!file.read(text.data(), fileSize)) {
		return E_FAIL;
	}

	Lut3D::LutData_t lut;
	bool loaded = false;
	const size_t dot = path.find_last_of(L'.');
	if (dot != std::wstring::npos) {
		std::wstring ext = path.substr(dot);
		std::transform(ext.begin(), ext.end(), ext.begin(), std::towlower);
		if (ext == L".3dl") {
			loaded = Lut3D::Load3dlText(text, lut);
		} else if (ext == L".cube") {
			loaded = Lut3D::LoadCubeText(text, lut);
		}
	}
	if (!loaded || !lut.Valid()) {
		return E_INVALIDARG;
	}

	D3D11_TEXTURE3D_DESC desc = {};
	desc.Width = lut.size;
	desc.Height = lut.size;
	desc.Depth = lut.size;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA initData = {};
	initData.pSysMem = lut.rgba.data();
	initData.SysMemPitch = lut.size * sizeof(float) * 4;
	initData.SysMemSlicePitch = initData.SysMemPitch * lut.size;

	HRESULT hr = m_pDevice->CreateTexture3D(&desc, &initData, &m_pLut3D);
	if (FAILED(hr)) {
		ReleaseLut3D();
		return hr;
	}
	hr = m_pDevice->CreateShaderResourceView(m_pLut3D, nullptr, &m_pLut3DSRV);
	if (FAILED(hr)) {
		ReleaseLut3D();
		return hr;
	}

	m_uLut3DSize = lut.size;
	m_sLoadedLut3DPath = path;
	return S_OK;
}

void CDX11VideoProcessor::UpdateAutoProfile()
{
	m_DisplayProfile.preferBt1886 = m_bAutoProfileBt1886;
	AutoProfile::ContentProfile_t content = {};
	if (m_Dovi.bValid) {
		content.type = AutoProfile::ContentType::DoVi;
	} else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084) {
		content.type = AutoProfile::ContentType::Hdr10;
	} else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
		content.type = AutoProfile::ContentType::Hlg;
	} else {
		content.type = AutoProfile::ContentType::Sdr;
	}
	content.bitDepth = m_iProfileBitDepth > 0 ? m_iProfileBitDepth : 8;
	content.hdrPassthrough = IsHdrPassthroughActive();
	if (m_srcRectWidth > 0 && m_srcRectHeight > 0 && !m_videoRect.IsRectEmpty()) {
		const UINT shownSrcW = (m_iRotation == 90 || m_iRotation == 270) ? m_srcRectHeight : m_srcRectWidth;
		const UINT shownSrcH = (m_iRotation == 90 || m_iRotation == 270) ? m_srcRectWidth : m_srcRectHeight;
		const float sx = static_cast<float>(m_videoRect.Width()) / static_cast<float>(std::max(1u, shownSrcW));
		const float sy = static_cast<float>(m_videoRect.Height()) / static_cast<float>(std::max(1u, shownSrcH));
		content.scaleRatio = (sx > 0.0f && sy > 0.0f && std::fabs(std::log(sy)) > std::fabs(std::log(sx))) ? sy : sx;
	}

	SYSTEM_POWER_STATUS sps = {};
	const bool onBattery = GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0;
	AutoProfile::GpuProfile_t gpu = {};
	gpu.supportsD3D11VP = m_D3D11VP.IsVideoDeviceOk();
	gpu.supportsSM5 = HdrMeasureSupported();
	gpu.qualityTier = m_GpuGovernor.Tier();
	gpu.onBattery = onBattery;

	m_ResolvedProfile = AutoProfile::ResolveAutoProfile(m_DisplayProfile, content, gpu);
}

void CDX11VideoProcessor::SyncSuperRes()
{
	if (!m_D3D11VP.IsReady()) {
		m_bVPUseSuperRes = false;
		m_iAppliedSuperRes = -1;
		return;
	}
	int superRes = SUPERRES_Disable;
	const bool acmBlocksSuperRes = m_bACMEnabled && !m_bVPUseRTXVideoHDR
		&& (m_srcParams.CDepth > 8 || m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM);
	if (EffectiveVPScaling() && !acmBlocksSuperRes) {
		superRes = m_iVPSuperRes;
	}
	if (superRes != m_iAppliedSuperRes) {
		m_bVPUseSuperRes = (m_D3D11VP.SetSuperRes(superRes) == S_OK);
		m_iAppliedSuperRes = superRes;
	}
}

void CDX11VideoProcessor::ReleaseEwaJinc3Luts()
{
	if (m_uActiveUpscaleLutCount == 1 && m_pActiveUpscaleLutSRVs[0] != nullptr
		&& (m_pActiveUpscaleLutSRVs[0] == m_pEwaJinc3LutSRV.p || m_pActiveUpscaleLutSRVs[0] == m_pEwaJinc3SharpLutSRV.p)) {
		m_uActiveUpscaleLutCount = 0;
		m_pActiveUpscaleLutSRVs[0] = nullptr;
		m_bActiveUpscaleLutNearest[0] = false;
	}
	m_pEwaJinc3LutSRV.Release();
	m_pEwaJinc3Lut.Release();
	m_pEwaJinc3SharpLutSRV.Release();
	m_pEwaJinc3SharpLut.Release();
}

void CDX11VideoProcessor::ReleaseRavuZoomLut()
{
	for (UINT i = 0; i < m_uActiveUpscaleLutCount; i++) {
		if (m_pRavuZoomLutSRVs[i].p != nullptr && m_pActiveUpscaleLutSRVs[i] == m_pRavuZoomLutSRVs[i].p) {
			m_uActiveUpscaleLutCount = 0;
			for (UINT j = 0; j < MAX_UPSCALE_LUTS; j++) {
				m_pActiveUpscaleLutSRVs[j] = nullptr;
				m_bActiveUpscaleLutNearest[j] = false;
			}
			break;
		}
	}
	for (UINT i = 0; i < MAX_UPSCALE_LUTS; i++) {
		m_pRavuZoomLutSRVs[i].Release();
		m_pRavuZoomLuts[i].Release();
		m_bRavuZoomLutNearest[i] = false;
	}
	m_uRavuZoomLutCount = 0;
}

HRESULT CDX11VideoProcessor::EnsureRavuZoomLut()
{
	if (m_uRavuZoomLutCount > 0 && m_pRavuZoomLutSRVs[0]) {
		return S_OK;
	}
	if (!m_pDevice) {
		return E_POINTER;
	}
	ReleaseRavuZoomLut();

	LPVOID data = nullptr;
	DWORD size = 0;
	HRESULT hr = GetDataFromResource(data, size, IDF_RAVU_ZOOM_AR_R3_LUT);
	if (FAILED(hr) || !data) {
		return FAILED(hr) ? hr : E_FAIL;
	}

	struct RavuLutContainerHeader {
		uint32_t magic;
		uint32_t count;
	};
	struct RavuLutEntryHeader {
		uint32_t width;
		uint32_t height;
		uint32_t format;
		uint32_t filter; // 0 = LINEAR, 1 = NEAREST
		uint32_t dataSize;
	};
	static_assert(sizeof(RavuLutContainerHeader) == 8);
	static_assert(sizeof(RavuLutEntryHeader) == 20);

	if (size < sizeof(RavuLutContainerHeader)) {
		return E_INVALIDARG;
	}
	const BYTE* base = static_cast<const BYTE*>(data);
	RavuLutContainerHeader hdr = {};
	memcpy(&hdr, base, sizeof(hdr));
	if (hdr.magic != 0x335A5652u || hdr.count == 0 || hdr.count > MAX_UPSCALE_LUTS) {
		return E_INVALIDARG;
	}

	uint64_t offset = sizeof(RavuLutContainerHeader);
	for (UINT i = 0; i < hdr.count; i++) {
		if (offset + sizeof(RavuLutEntryHeader) > size) {
			ReleaseRavuZoomLut();
			return E_INVALIDARG;
		}
		RavuLutEntryHeader entry = {};
		memcpy(&entry, base + offset, sizeof(entry));
		offset += sizeof(RavuLutEntryHeader);

		if (entry.width == 0 || entry.height == 0 || entry.width > 16384u || entry.height > 16384u || entry.filter > 1u) {
			ReleaseRavuZoomLut();
			return E_INVALIDARG;
		}

		DXGI_FORMAT dxgiFmt = DXGI_FORMAT_UNKNOWN;
		UINT bpp = 0;
		switch (entry.format) {
		case 1:  dxgiFmt = DXGI_FORMAT_R16G16B16A16_FLOAT; bpp = 8;  break;
		case 2:  dxgiFmt = DXGI_FORMAT_R32G32B32A32_FLOAT; bpp = 16; break;
		case 3:  dxgiFmt = DXGI_FORMAT_R16_FLOAT;          bpp = 2;  break;
		case 4:  dxgiFmt = DXGI_FORMAT_R32_FLOAT;          bpp = 4;  break;
		case 5:  dxgiFmt = DXGI_FORMAT_R16G16_FLOAT;       bpp = 4;  break;
		case 6:  dxgiFmt = DXGI_FORMAT_R32G32_FLOAT;       bpp = 8;  break;
		case 7:  dxgiFmt = DXGI_FORMAT_R8_UNORM;           bpp = 1;  break;
		case 8:  dxgiFmt = DXGI_FORMAT_R8G8_UNORM;         bpp = 2;  break;
		case 9:  dxgiFmt = DXGI_FORMAT_R8G8B8A8_UNORM;     bpp = 4;  break;
		case 10: dxgiFmt = DXGI_FORMAT_R16_UNORM;          bpp = 2;  break;
		case 11: dxgiFmt = DXGI_FORMAT_R16G16_UNORM;       bpp = 4;  break;
		case 12: dxgiFmt = DXGI_FORMAT_R16G16B16A16_UNORM; bpp = 8;  break;
		default:
			ReleaseRavuZoomLut();
			return E_INVALIDARG;
		}

		const uint64_t expectedDataSize = static_cast<uint64_t>(entry.width) * entry.height * bpp;
		if (entry.dataSize != expectedDataSize || offset + expectedDataSize > size) {
			ReleaseRavuZoomLut();
			return E_INVALIDARG;
		}

		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = entry.width;
		desc.Height = entry.height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = dxgiFmt;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA initData = {};
		initData.pSysMem = base + offset;
		initData.SysMemPitch = entry.width * bpp;

		offset += expectedDataSize;

		hr = m_pDevice->CreateTexture2D(&desc, &initData, &m_pRavuZoomLuts[i]);
		if (FAILED(hr)) {
			ReleaseRavuZoomLut();
			return hr;
		}
		hr = m_pDevice->CreateShaderResourceView(m_pRavuZoomLuts[i], nullptr, &m_pRavuZoomLutSRVs[i]);
		if (FAILED(hr)) {
			ReleaseRavuZoomLut();
			return hr;
		}
		m_bRavuZoomLutNearest[i] = (entry.filter == 1u);
	}

	if (offset != size) {
		ReleaseRavuZoomLut();
		return E_INVALIDARG;
	}
	m_uRavuZoomLutCount = hdr.count;
	return S_OK;
}

HRESULT CDX11VideoProcessor::EnsureEwaJinc3Luts()
{
	if (m_pEwaJinc3LutSRV && m_pEwaJinc3SharpLutSRV) {
		return S_OK;
	}
	if (!m_pDevice) {
		return E_POINTER;
	}
	ReleaseEwaJinc3Luts();

	auto createLut = [this](double blur, CComPtr<ID3D11Texture2D>& outTex, CComPtr<ID3D11ShaderResourceView>& outSRV) -> HRESULT {
		const std::vector<float> data = EwaJinc::BuildLut(blur, EwaJinc::LUT_SIZE);
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width = EwaJinc::LUT_SIZE;
		desc.Height = 1;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA initData = {};
		initData.pSysMem = data.data();
		initData.SysMemPitch = static_cast<UINT>(data.size() * sizeof(float));

		HRESULT hr = m_pDevice->CreateTexture2D(&desc, &initData, &outTex);
		if (FAILED(hr)) {
			return hr;
		}
		hr = m_pDevice->CreateShaderResourceView(outTex, nullptr, &outSRV);
		if (FAILED(hr)) {
			outTex.Release();
		}
		return hr;
	};

	HRESULT hr = createLut(EwaJinc::BLUR_LANCZOS, m_pEwaJinc3Lut, m_pEwaJinc3LutSRV);
	if (SUCCEEDED(hr)) {
		hr = createLut(EwaJinc::BLUR_LANCZOSSHARP, m_pEwaJinc3SharpLut, m_pEwaJinc3SharpLutSRV);
	}
	if (FAILED(hr)) {
		ReleaseEwaJinc3Luts();
	}
	return hr;
}

void CDX11VideoProcessor::UpdateUpscalingShaders()
{
	m_pShaderUpscaleX.Release();
	m_pShaderUpscaleY.Release();
	m_uActiveUpscaleLutCount = 0;
	for (UINT i = 0; i < MAX_UPSCALE_LUTS; i++) {
		m_pActiveUpscaleLutSRVs[i] = nullptr;
		m_bActiveUpscaleLutNearest[i] = false;
	}

	if (m_iUpscaling != UPSCALE_Nearest) {
		if (m_iUpscaling == UPSCALE_EwaJinc3 || m_iUpscaling == UPSCALE_EwaJinc3Sharp) {
			if (SUCCEEDED(EnsureEwaJinc3Luts())
				&& SUCCEEDED(CreatePShaderFromResource(&m_pShaderUpscaleX, s_Upscaling11ResIDs[m_iUpscaling].shaderX))) {
				m_pShaderUpscaleY = m_pShaderUpscaleX;
				m_uActiveUpscaleLutCount = 1;
				m_pActiveUpscaleLutSRVs[0] = (m_iUpscaling == UPSCALE_EwaJinc3Sharp) ? m_pEwaJinc3SharpLutSRV.p : m_pEwaJinc3LutSRV.p;
				m_bActiveUpscaleLutNearest[0] = false;
			} else {
				// Graceful fallback to Jinc2m if LUT or shader creation fails
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleX, IDF_PS_11_INTERP_JINC2));
				m_pShaderUpscaleY = m_pShaderUpscaleX;
			}
		} else if (m_iUpscaling == UPSCALE_RavuZoomArR3) {
			if (SUCCEEDED(EnsureRavuZoomLut())
				&& SUCCEEDED(CreatePShaderFromResource(&m_pShaderUpscaleX, s_Upscaling11ResIDs[m_iUpscaling].shaderX))) {
				m_pShaderUpscaleY = m_pShaderUpscaleX;
				m_uActiveUpscaleLutCount = m_uRavuZoomLutCount;
				for (UINT i = 0; i < m_uRavuZoomLutCount; i++) {
					m_pActiveUpscaleLutSRVs[i] = m_pRavuZoomLutSRVs[i].p;
					m_bActiveUpscaleLutNearest[i] = m_bRavuZoomLutNearest[i];
				}
			} else if (SUCCEEDED(EnsureEwaJinc3Luts())
				&& SUCCEEDED(CreatePShaderFromResource(&m_pShaderUpscaleX, IDF_PS_11_INTERP_EWAJINC3))) {
				m_pShaderUpscaleY = m_pShaderUpscaleX;
				m_uActiveUpscaleLutCount = 1;
				m_pActiveUpscaleLutSRVs[0] = m_pEwaJinc3SharpLutSRV.p;
				m_bActiveUpscaleLutNearest[0] = false;
			} else {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleX, IDF_PS_11_INTERP_JINC2));
				m_pShaderUpscaleY = m_pShaderUpscaleX;
			}
		} else {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleX, s_Upscaling11ResIDs[m_iUpscaling].shaderX));
			if (m_iUpscaling == UPSCALE_Jinc2) {
				m_pShaderUpscaleY = m_pShaderUpscaleX;
			} else {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderUpscaleY, s_Upscaling11ResIDs[m_iUpscaling].shaderY));
			}
		}
	}

	UpdateScalingStrings();
}

void CDX11VideoProcessor::UpdateDownscalingShaders()
{
	m_pShaderDownscaleX.Release();
	m_pShaderDownscaleY.Release();

	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleX, s_Downscaling11ResIDs[m_iDownscaling].shaderX));
	EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pShaderDownscaleY, s_Downscaling11ResIDs[m_iDownscaling].shaderY));

	UpdateScalingStrings();
}

HRESULT CDX11VideoProcessor::UpdateConvertColorShader()
{
	m_pPSConvertColor.Release();
	m_pPSConvertColorDeint.Release();
	ID3DBlob* pShaderCode = nullptr;

	SetShaderConvertColorParams(); // depends on the same settings as the shader

	const bool passthrough = IsHdrPassthroughActive();
	int convertType = (m_bConvertToSdr && !passthrough) ? SHADER_CONVERT_TO_SDR
		: (passthrough && m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) ? SHADER_CONVERT_TO_PQ
		: SHADER_CONVERT_NONE;

	MediaSideDataDOVIMetadata* pDOVIMetadata = m_Dovi.bValid ? &m_Dovi.msd : nullptr;

	const int satMode = EffectiveSaturationMode();
	HRESULT hr = GetShaderConvertColor(true,
		m_srcWidth,
		m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
		m_srcRect, m_srcParams, m_srcExFmt, pDOVIMetadata,
		m_iChromaScaling, convertType, false, m_bSdrToneMapping, satMode >= SATMODE_LinearLight, satMode == SATMODE_LinearLightClip, satMode == SATMODE_Oklab,
		&pShaderCode);
	if (S_OK == hr) {
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColor);
		pShaderCode->Release();
	}

	if (m_bInterlaced && m_srcParams.Subsampling == 420 && m_srcParams.pDX11Planes) {
		hr = GetShaderConvertColor(true,
			m_srcWidth,
			m_TexSrcVideo.desc.Width, m_TexSrcVideo.desc.Height,
			m_srcRect, m_srcParams, m_srcExFmt, pDOVIMetadata,
			m_iChromaScaling, convertType, true, m_bSdrToneMapping, satMode >= SATMODE_LinearLight, satMode == SATMODE_LinearLightClip, satMode == SATMODE_Oklab,
			&pShaderCode);
		if (S_OK == hr) {
			hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPSConvertColorDeint);
			pShaderCode->Release();
		}
	}

	if (FAILED(hr)) {
		ASSERT(0);
		UINT resid = 0;
		if (m_srcParams.cformat == CF_YUY2) {
			resid = IDF_PS_11_CONVERT_YUY2;
		}
		else if (m_srcParams.pDX11Planes) {
			if (m_srcParams.pDX11Planes->FmtPlane3) {
				if (m_srcParams.cformat == CF_YV12 || m_srcParams.cformat == CF_YV16 || m_srcParams.cformat == CF_YV24) {
					resid = IDF_PS_11_CONVERT_PLANAR_YV;
				} else {
					resid = IDF_PS_11_CONVERT_PLANAR;
				}
			} else {
				resid = IDF_PS_11_CONVERT_BIPLANAR;
			}
		}
		else {
			resid = IDF_PS_11_CONVERT_COLOR;
		}
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSConvertColor, resid));

		return S_FALSE;
	}

	return hr;
}

void CDX11VideoProcessor::UpdateBitmapShader()
{
	if (m_bPGSSubtitles && SourceIsHDR10()) {
		if (IsHdrPassthroughActive()) {
			float SDR_peak_lum;
			switch (m_iHdrOsdBrightness) {
				default:
					SDR_peak_lum = 100;
					break;
				case 1:
					SDR_peak_lum = 50;
					break;
				case 2:
					SDR_peak_lum = 30;
					break;
			}

			m_pPS_BitmapToFrame = m_pPS_Simple;
			m_dwStatsTextColor = TransferPQ(D3DCOLOR_XRGB(255, 255, 255), SDR_peak_lum);
		} else {
			if (m_bConvertToSdr) {
				m_pPS_BitmapToFrame.Release();
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_BitmapToFrame, IDF_PS_11_CONVERT_PQ_TO_SDR));
			} else {
				m_pPS_BitmapToFrame = m_pPS_Simple;
			}
			m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);
		}

		return;
	}

	if (IsHdrPassthroughActive()
			&& (SourceIsHDR() || m_bVPUseRTXVideoHDR)) {
		UINT resid;
		float SDR_peak_lum;
		switch (m_iHdrOsdBrightness) {
		default:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ;
			SDR_peak_lum = 100;
			break;
		case 1:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ1;
			SDR_peak_lum = 50;
			break;
		case 2:
			resid = IDF_PS_11_CONVERT_BITMAP_TO_PQ2;
			SDR_peak_lum = 30;
			break;
		}
		m_pPS_BitmapToFrame.Release();
		EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPS_BitmapToFrame, resid));
		m_dwStatsTextColor = TransferPQ(D3DCOLOR_XRGB(255, 255, 255), SDR_peak_lum);
	}
	else {
		m_pPS_BitmapToFrame = m_pPS_Simple;
		m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);
	}
}

HRESULT CDX11VideoProcessor::D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second)
{
	HRESULT hr = m_D3D11VP.SetRectangles(srcRect, dstRect);

	hr = m_D3D11VP.Process(pRenderTarget, m_SampleFormat, second);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::ProcessD3D11() : m_D3D11VP.Process() failed with error {}", HR2Str(hr));
	}

	return hr;
}

HRESULT CDX11VideoProcessor::ConvertColorPass(ID3D11Texture2D* pRenderTarget)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"ConvertColorPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_VIEWPORT VP;
	VP.TopLeftX = 0;
	VP.TopLeftY = 0;
	VP.Width = (FLOAT)m_TexConvertOutput.desc.Width;
	VP.Height = (FLOAT)m_TexConvertOutput.desc.Height;
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	const UINT Stride = sizeof(VERTEX);
	const UINT Offset = 0;

	// Set resources
	m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
	m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView.p, nullptr);
	m_pDeviceContext->RSSetViewports(1, &VP);
	m_pDeviceContext->OMSetBlendState(nullptr, nullptr, D3D11_DEFAULT_SAMPLE_MASK);
	m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
	if (m_bDeintBlend && m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE && m_pPSConvertColorDeint) {
		m_pDeviceContext->PSSetShader(m_pPSConvertColorDeint, nullptr, 0);
	} else {
		m_pDeviceContext->PSSetShader(m_pPSConvertColor, nullptr, 0);
	}
	m_pDeviceContext->PSSetShaderResources(0, 1, &m_TexSrcVideo.pShaderResource.p);
	m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexSrcVideo.pShaderResource2.p);
	m_pDeviceContext->PSSetShaderResources(2, 1, &m_TexSrcVideo.pShaderResource3.p);
	m_pDeviceContext->PSSetSamplers(0, 1, &m_pSamplerPoint.p);
	m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerLinear.p);
	m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_PSConvColorData.pConstants);
	m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pCorrectionConstants.p);
	m_pDeviceContext->PSSetConstantBuffers(2, 1, &m_pDoviCurvesConstantBuffer.p);
	if (m_pDoViDynamicConstants) {
		m_pDeviceContext->PSSetConstantBuffers(3, 1, &m_pDoViDynamicConstants.p);
	}
	m_pDeviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	m_pDeviceContext->IASetVertexBuffers(0, 1, &m_PSConvColorData.pVertexBuffer, &Stride, &Offset);

	// Draw textured quad onto render target
	m_pDeviceContext->Draw(4, 0);

	ID3D11ShaderResourceView* views[3] = {};
	m_pDeviceContext->PSSetShaderResources(0, 3, views);

	return hr;
}

HRESULT CDX11VideoProcessor::ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation)
{
	HRESULT hr = S_OK;
	const int w2 = dstRect.Width();
	const int h2 = dstRect.Height();
	const int k = m_bInterpolateAt50pct ? 2 : 1;

	int w1, h1;
	bool isPhysicalDownX, isPhysicalDownY;
	ID3D11PixelShader* resizerX;
	ID3D11PixelShader* resizerY;
	if (rotation == 90 || rotation == 270) {
		w1 = srcRect.Height();
		h1 = srcRect.Width();
		const bool useDownShaderX = (w1 > k * w2);
		const bool useDownShaderY = (h1 > k * h2);
		isPhysicalDownX = (w1 > w2);
		isPhysicalDownY = (h1 > h2);
		resizerX = (w1 == w2) ? nullptr : useDownShaderX ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p; // use Y scaling here
		if (resizerX) {
			resizerY = (h1 == h2) ? nullptr : useDownShaderY ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
		} else {
			resizerY = (h1 == h2) ? nullptr : useDownShaderY ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p; // use X scaling here
		}
	} else {
		w1 = srcRect.Width();
		h1 = srcRect.Height();
		const bool useDownShaderX = (w1 > k * w2);
		const bool useDownShaderY = (h1 > k * h2);
		isPhysicalDownX = (w1 > w2);
		isPhysicalDownY = (h1 > h2);
		resizerX = (w1 == w2) ? nullptr : useDownShaderX ? m_pShaderDownscaleX.p : m_pShaderUpscaleX.p;
		resizerY = (h1 == h2) ? nullptr : useDownShaderY ? m_pShaderDownscaleY.p : m_pShaderUpscaleY.p;
	}

	if (resizerX && resizerY) {
		// two pass resize

		D3D11_TEXTURE2D_DESC desc;
		pRenderTarget->GetDesc(&desc);

		if (resizerX == resizerY) {
			// one pass resize
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, m_bFlip, isPhysicalDownX || isPhysicalDownY);
			DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

			return hr;
		}

		// check intermediate texture
		const UINT texWidth  = desc.Width;
		const UINT texHeight = h1;

		if (m_TexResize.pTexture) {
			if (texWidth != m_TexResize.desc.Width || texHeight != m_TexResize.desc.Height) {
				m_TexResize.Release(); // need new texture
			}
		}

		if (!m_TexResize.pTexture) {
			// use only float textures here
			hr = m_TexResize.Create(m_pDevice, DXGI_FORMAT_R16G16B16A16_FLOAT, texWidth, texHeight, Tex2D_DefaultShaderRTarget);
			if (FAILED(hr)) {
				DLog(L"CDX11VideoProcessor::ResizeShaderPass() : m_TexResize.Create() failed with error {}", HR2Str(hr));
				return hr;
			}
		}

		CRect resizeRect(dstRect.left, 0, dstRect.right, texHeight);

		// First resize pass
		hr = TextureResizeShader(Tex, m_TexResize.pTexture, srcRect, resizeRect, resizerX, rotation, m_bFlip, isPhysicalDownX);
		// Second resize pass
		hr = TextureResizeShader(m_TexResize, pRenderTarget, resizeRect, dstRect, resizerY, 0, false, isPhysicalDownY);
	}
	else {
		if (resizerX) {
			// one pass resize for width
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerX, rotation, m_bFlip, isPhysicalDownX);
		}
		else if (resizerY) {
			// one pass resize for height
			hr = TextureResizeShader(Tex, pRenderTarget, srcRect, dstRect, resizerY, rotation, m_bFlip, isPhysicalDownY);
		}
		else {
			// no resize
			hr = TextureCopyRect(Tex, pRenderTarget, srcRect, dstRect, m_pPS_Simple, nullptr, rotation, m_bFlip);
		}
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::ResizeShaderPass() : failed with error {}", HR2Str(hr));

	return hr;
}

HRESULT CDX11VideoProcessor::FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect)
{
	CComPtr<ID3D11RenderTargetView> pRenderTargetView;

	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : CreateRenderTargetView() failed with error {}", HR2Str(hr));
		return hr;
	}

	hr = FillVertexBuffer(m_pDeviceContext, m_pVertexBuffer, Tex.desc.Width, Tex.desc.Height, srcRect, 0, false);
	if (FAILED(hr)) {
		return hr;
	}

	const bool useUserLut = (!m_bAbBypass && m_pLut3DSRV && m_uLut3DSize >= 2 && IsLut3DAllowed());
	const bool useDisplayLut = (!useUserLut && !m_bAbBypass && !m_bSkipDisplayLut && m_pDisplayLutSRV && IsLut3DAllowed());
	const bool useLut = useUserLut || useDisplayLut;
	const UINT lutSize = useUserLut ? m_uLut3DSize : DisplayLut::SIZE;
	const bool allowFx = !m_bAbBypass && AllowSdrPostFx();
	D3D11_TEXTURE2D_DESC rtDesc = {};
	pRenderTarget->GetDesc(&rtDesc);
	const bool dstIs8Bit = (rtDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || rtDesc.Format == DXGI_FORMAT_B8G8R8X8_UNORM
		|| rtDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
	const bool srcIs8Bit = (Tex.desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || Tex.desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM
		|| Tex.desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
	const bool needDither =
		(dstIs8Bit && !srcIs8Bit)
		|| (rtDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM && Tex.desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
	const bool hasFloatFx = useLut || (allowFx && (m_fFilmGrainStrength > 0.0f || m_fCasSharpness > 0.0f));
	const bool applyDither = m_bUseDither && m_TexDither.pTexture && (needDither || hasFloatFx);
	const float invW = 1.0f / Tex.desc.Width;
	const float invH = 1.0f / Tex.desc.Height;
	PS_FINAL_PASS_CONSTANTS constants = {
		{ (float)Tex.desc.Width / dither_size, (float)Tex.desc.Height / dither_size },
		{ 0.0f, 0.0f },
		{ useLut ? (lutSize - 1.0f) / lutSize : 0.0f, useLut ? 0.5f / lutSize : 0.0f, useLut ? 1.0f : 0.0f, 0.0f },
		{ allowFx ? m_fFilmGrainStrength : 0.0f, static_cast<float>(m_SampleCounter & 0x7FFFFFu), allowFx ? m_fCasSharpness : 0.0f, 0.0f },
		{ invW, invH, applyDither ? 1.0f : 0.0f, 0.0f },
		{
			(static_cast<float>(srcRect.left) + 0.5f) * invW,
			(static_cast<float>(srcRect.top) + 0.5f) * invH,
			(static_cast<float>(std::max(srcRect.left, srcRect.right - 1)) + 0.5f) * invW,
			(static_cast<float>(std::max(srcRect.top, srcRect.bottom - 1)) + 0.5f) * invH
		}
	};
	m_bDitherUsed = applyDither;
	ComputeDitherR2Offset(m_SampleCounter, constants.ditherOffset[0], constants.ditherOffset[1]);
	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pFinalPassConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::FinalPass() : Map() failed with error {}", HR2Str(hr));
		return hr;
	}

	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pFinalPassConstantBuffer, 0);

	D3D11_VIEWPORT VP;
	VP.TopLeftX = (FLOAT)dstRect.left;
	VP.TopLeftY = (FLOAT)dstRect.top;
	VP.Width    = (FLOAT)dstRect.Width();
	VP.Height   = (FLOAT)dstRect.Height();
	VP.MinDepth = 0.0f;
	VP.MaxDepth = 1.0f;

	// Set resources
	if (m_TexDither.pShaderResource) {
		m_pDeviceContext->PSSetShaderResources(1, 1, &m_TexDither.pShaderResource.p);
		m_pDeviceContext->PSSetSamplers(1, 1, &m_pSamplerDither.p);
	}
	if (useLut) {
		m_pDeviceContext->PSSetShaderResources(2, 1, useUserLut ? &m_pLut3DSRV.p : &m_pDisplayLutSRV.p);
		m_pDeviceContext->PSSetSamplers(2, 1, &m_pSamplerLinearClamp.p);
	}

	TextureBlt11(m_pDeviceContext, pRenderTargetView, VP, m_pVSimpleInputLayout, m_pVS_Simple, m_pPSFinalPass, Tex.pShaderResource, m_pSamplerPoint, m_pFinalPassConstantBuffer, m_pVertexBuffer);

	ID3D11ShaderResourceView* views[2] = {};
	m_pDeviceContext->PSSetShaderResources(1, 2, views);

	return hr;
}

void CDX11VideoProcessor::DrawSubtitles(ID3D11Texture2D* pRenderTarget)
{
	HRESULT hr = S_OK;

	CComPtr<ISubPic> pSubPic = m_pFilter->GetSubPic(m_rtStart);
	if (pSubPic) {
		RECT rcSource, rcDest;
		hr = pSubPic->GetSourceAndDest(m_windowRect, m_videoRect, &rcSource, &rcDest, FALSE, {}, 0, FALSE);
		if (SUCCEEDED(hr)) {
			ID3D11RenderTargetView* pRenderTargetView;
			hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
			if (SUCCEEDED(hr)) {
				// Set render target and shaders
				m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
				m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
				m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
				m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
				if (m_bPGSSubtitles && SourceIsHDR10() && m_bConvertToSdr && m_pCorrectionConstants) {
					m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_pCorrectionConstants.p);
				}

				// call the function for drawing subtitles
				hr = pSubPic->AlphaBlt(&rcSource, &rcDest, nullptr);

				pRenderTargetView->Release();
			}
		}
		return;
	}

	if (m_pFilter->m_pSub11CallBack) {
		ID3D11RenderTargetView* pRenderTargetView;
		hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
		if (SUCCEEDED(hr)) {
			const CRect rSrcPri(POINT(0, 0), m_windowRect.Size());
			const CRect rDstVid(m_videoRect);
			const auto rtStart = m_pFilter->m_rtStartTime + m_rtStart;

			// Set render target and shaders
			m_pDeviceContext->OMSetRenderTargets(1, &pRenderTargetView, nullptr);
			m_pDeviceContext->IASetInputLayout(m_pVSimpleInputLayout);
			m_pDeviceContext->VSSetShader(m_pVS_Simple, nullptr, 0);
			m_pDeviceContext->PSSetShader(m_pPS_BitmapToFrame, nullptr, 0);
			if (m_bPGSSubtitles && SourceIsHDR10() && m_bConvertToSdr && m_pCorrectionConstants) {
				m_pDeviceContext->PSSetConstantBuffers(0, 1, &m_pCorrectionConstants.p);
			}

			// call the function for drawing subtitles
			hr = m_pFilter->m_pSub11CallBack->Render11(rtStart, 0, m_rtAvgTimePerFrame, rDstVid, rDstVid, rSrcPri,
													   1., m_iStereo3dTransform == 1 ? m_nStereoSubtitlesOffsetInPixels : 0);

			pRenderTargetView->Release();
		}
	}
}

bool CDX11VideoProcessor::IsDebandActive() const
{
	if ((m_iDebandStrength <= DEBAND_Off && m_iDebandFadeStrength <= 0) || !m_pPSDeband || !m_pDebandConstants) {
		return false;
	}

	// not for HDR that stays PQ/HLG encoded or RTX Video HDR: the thresholds are meant for SDR gamma encoded values
	if (IsHdrEncodedOutput() || m_bVPUseRTXVideoHDR) {
		return false;
	}

	return true;
}

// Fade detection. A small copy of every frame is read back (two frames later, so the GPU is never waited for)
// and given to the detector, see FadeDetector.h.
void CDX11VideoProcessor::ResetFadeDetection()
{
	m_FadeFrame     = 0;
	m_FadeMapFails  = 0;
	m_FadeSampleId  = UINT_MAX;
	m_FadeDetector.Reset();
	m_ActiveAreaDetector.Reset();
}

void CDX11VideoProcessor::UpdateFadeDetection(Tex2D_t* pInputTexture, const CRect& srcRect, const double rateScale)
{
	if (!m_pPSFadeDown || !m_pFadeConstants) {
		return;
	}

	constexpr UINT W = CFadeDetector::WIDTH;
	constexpr UINT H = CFadeDetector::HEIGHT;
	constexpr DXGI_FORMAT fmt = DXGI_FORMAT_R16_UNORM; // 16-bit luma: no 8-bit rounding of the small averaged differences

	HRESULT hr = m_TexFadeSmall.CheckCreate(m_pDevice, fmt, W, H, Tex2D_DefaultShaderRTarget);
	if (FAILED(hr)) {
		return;
	}

	if (!m_pFadeStaging[0]) {
		D3D11_TEXTURE2D_DESC desc = {};
		desc.Width            = W;
		desc.Height           = H;
		desc.MipLevels        = 1;
		desc.ArraySize        = 1;
		desc.Format           = fmt;
		desc.SampleDesc.Count = 1;
		desc.Usage            = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags   = D3D11_CPU_ACCESS_READ;
		for (auto& tex : m_pFadeStaging) {
			if (FAILED(m_pDevice->CreateTexture2D(&desc, nullptr, &tex))) {
				for (auto& t : m_pFadeStaging) {
					t.Release();
				}
				return;
			}
		}
	}

	// every pixel of the small copy averages the cell of the picture it covers
	const PS_FADE_CONSTANTS constants = {
		{ (float)srcRect.left, (float)srcRect.top, (float)srcRect.Width() / W, (float)srcRect.Height() / H },
		{ (float)(srcRect.right - 1), (float)(srcRect.bottom - 1), 0.0f, 0.0f }
	};
	D3D11_MAPPED_SUBRESOURCE mrc;
	hr = m_pDeviceContext->Map(m_pFadeConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mrc);
	if (FAILED(hr)) {
		return;
	}
	memcpy(mrc.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pFadeConstants, 0);

	hr = TextureCopyRect(*pInputTexture, m_TexFadeSmall.pTexture, srcRect, CRect(0, 0, W, H), m_pPSFadeDown, m_pFadeConstants, 0, false);
	if (FAILED(hr)) {
		return;
	}

	m_pDeviceContext->CopyResource(m_pFadeStaging[m_FadeFrame % 3], m_TexFadeSmall.pTexture);
	m_FadeFrame++;
	if (m_FadeFrame < 3) {
		return;
	}

	// the copy made two frames ago (m_FadeFrame - 3 is in the same slot as m_FadeFrame % 3)
	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pFadeStaging[m_FadeFrame % 3], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mr);
	if (hr != S_OK) {
		// not ready: the sequence of frames is broken. If the GPU stays busy for a while, forget the state.
		m_FadeDetector.BreakSequence();
		if (++m_FadeMapFails >= 6) {
			m_FadeDetector.Reset();
	m_ActiveAreaDetector.Reset();
			m_FadeMapFails = 0;
		}
		return;
	}
	m_FadeMapFails = 0;

	m_FadeLuma.resize(CFadeDetector::COUNT);
	for (UINT y = 0; y < H; y++) {
		const uint16_t* row = (const uint16_t*)((const BYTE*)mr.pData + (size_t)y * mr.RowPitch);
		float* dst = &m_FadeLuma[(size_t)y * W];
		for (UINT x = 0; x < W; x++) {
			dst[x] = row[x] * (1.0f / 65535.0f);
		}
	}
	m_pDeviceContext->Unmap(m_pFadeStaging[m_FadeFrame % 3], 0);

	// On D3D11VP, UpdateFadeDetection runs before PQ->SDR correction, so the input texture is still PQ-encoded.
	const bool hdrOut = !m_bConvertToSdr || IsHdrPassthroughActive();
	const bool inputIsPQ = (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084
			&& (m_D3D11VP.IsReady() || hdrOut))
		|| (m_Dovi.bValid && hdrOut)
		|| (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG && IsHdrPassthroughActive() && !m_D3D11VP.IsReady());
	const float barThresh = inputIsPQ ? 0.022f : CActiveAreaDetector::BAR_THRESH;
	m_ActiveAreaDetector.Update(m_FadeLuma.data(), barThresh);
	m_FadeDetector.Update(m_FadeLuma.data(), rateScale);
}

// GPU time of the passes above and the debanding, only measured while the statistics are shown.
void CDX11VideoProcessor::StartDebandTimer()
{
	if (m_QueryPending >= std::size(m_pQDisjoint)) {
		return; // all sets are still in flight
	}

	if (!m_pQDisjoint[m_QueryWrite]) {
		for (UINT i = 0; i < std::size(m_pQDisjoint); i++) {
			D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			if (FAILED(m_pDevice->CreateQuery(&qd, &m_pQDisjoint[i]))) { ReleaseDebandTimer(); return; }
			qd.Query = D3D11_QUERY_TIMESTAMP;
			if (FAILED(m_pDevice->CreateQuery(&qd, &m_pQStart[i])) || FAILED(m_pDevice->CreateQuery(&qd, &m_pQEnd[i]))) { ReleaseDebandTimer(); return; }
		}
	}

	m_pDeviceContext->Begin(m_pQDisjoint[m_QueryWrite]);
	m_pDeviceContext->End(m_pQStart[m_QueryWrite]);
	m_bDebandTimerOpen = true;
}

void CDX11VideoProcessor::StopDebandTimer()
{
	if (!m_bDebandTimerOpen) {
		return;
	}
	m_bDebandTimerOpen = false;

	m_pDeviceContext->End(m_pQEnd[m_QueryWrite]);
	m_pDeviceContext->End(m_pQDisjoint[m_QueryWrite]);
	m_QueryWrite = (m_QueryWrite + 1) % std::size(m_pQDisjoint);
	m_QueryPending++;
}

void CDX11VideoProcessor::CollectDebandTimer()
{
	while (m_QueryPending) {
		const UINT r = m_QueryRead;

		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
		if (S_OK != m_pDeviceContext->GetData(m_pQDisjoint[r], &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH)) {
			break; // not ready yet
		}

		UINT64 t0 = 0, t1 = 0;
		if (S_OK == m_pDeviceContext->GetData(m_pQStart[r], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH)
				&& S_OK == m_pDeviceContext->GetData(m_pQEnd[r], &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH)
				&& !dj.Disjoint && dj.Frequency && t1 >= t0) {
			const float ms = (float)((double)(t1 - t0) * 1000.0 / (double)dj.Frequency);
			m_DebandGpuMs = m_DebandTimed ? m_DebandGpuMs * 0.9f + ms * 0.1f : ms;
			m_DebandTimed = true;
			const REFERENCE_TIME avgDur = m_rtAvgTimePerFrame > 0 ? m_rtAvgTimePerFrame : m_pFilter->m_FrameStats.GetAverageFrameDuration();
			if (m_bAutoProfile && m_fAbSplitX <= 0.0f && avgDur > 0) { // A/B doubles the work
				float budgetMs = static_cast<float>(avgDur) / 10000.0f;
				if (m_bDeintDouble && m_bInterlaced && m_D3D11VP.IsReady()) {
					budgetMs *= 0.5f; // two Render() calls per source frame
				}
				const int prevTier = m_GpuGovernor.Tier();
				if (m_GpuGovernor.Update(ms, budgetMs) != prevTier) {
					UpdateAutoProfile();
				}
			}
		}

		m_QueryRead = (r + 1) % std::size(m_pQDisjoint);
		m_QueryPending--;
	}
}

void CDX11VideoProcessor::ReleaseDebandTimer()
{
	for (UINT i = 0; i < std::size(m_pQDisjoint); i++) {
		m_pQDisjoint[i].Release();
		m_pQStart[i].Release();
		m_pQEnd[i].Release();
	}
	m_QueryWrite = m_QueryRead = m_QueryPending = 0;
	m_bDebandTimerOpen = false;
	m_DebandTimed = false;
}

// Debanding at the source resolution, after the color conversion and before the scaling.
// On success pInputTexture points to the debanded texture (same size as the input).
HRESULT CDX11VideoProcessor::DebandPass(Tex2D_t*& pInputTexture, const CRect& srcRect, const int strength)
{
	const UINT width  = pInputTexture->desc.Width;
	const UINT height = pInputTexture->desc.Height;

	HRESULT hr = m_TexDeband.CheckCreate(m_pDevice, m_InternalTexFmt, width, height, Tex2D_DefaultShaderRTarget);
	if (FAILED(hr)) {
		return hr;
	}

	struct Preset { float threshold; float thresholdChroma; float radius; int32_t iterations; };
	static const Preset presets[] = {
		{0.0f,         0.0f,         0.0f, 0}, // Off
		{2.0f / 255,   3.0f / 255,  16.0f, 1}, // Low
		{3.5f / 255,   5.25f / 255, 20.0f, 2}, // Medium
		{6.0f / 255,   9.0f / 255,  24.0f, 3}, // High
	};
	const Preset& preset = presets[std::clamp(strength, 1, 3)];

	// noise amplitude: match the output depth when using 16-bit float intermediate textures
	float grain = (m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM) ? (0.5f / 1023) : (0.5f / 255);
	if (m_InternalTexFmt == DXGI_FORMAT_B8G8R8A8_UNORM || m_InternalTexFmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
		grain = 1.0f / 255;
	}
	else if (m_InternalTexFmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
		grain = 1.0f / 1023;
	}

	const PS_DEBAND_CONSTANTS constants = {
		{ (float)srcRect.left, (float)srcRect.top, (float)(srcRect.right - 1), (float)(srcRect.bottom - 1) },
		preset.threshold,
		preset.radius,
		grain,
		m_SampleCounter, // a redraw of the same frame keeps the same noise
		preset.iterations,
		preset.thresholdChroma,
		2.0f, // maxDiffScale
		1.5f, // midDiffScale
	};

	D3D11_MAPPED_SUBRESOURCE mr;
	hr = m_pDeviceContext->Map(m_pDebandConstants, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
	if (FAILED(hr)) {
		return hr;
	}
	memcpy(mr.pData, &constants, sizeof(constants));
	m_pDeviceContext->Unmap(m_pDebandConstants, 0);

	const CRect rect(0, 0, width, height);
	hr = TextureCopyRect(*pInputTexture, m_TexDeband.pTexture, rect, rect, m_pPSDeband, m_pDebandConstants, 0, false);
	if (SUCCEEDED(hr)) {
		pInputTexture = &m_TexDeband;
	}

	return hr;
}

HRESULT CDX11VideoProcessor::Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second)
{
	HRESULT hr = S_OK;
	m_bDitherUsed = false;

	// with the auto profile the GPU governor needs the time of every frame, not only of the debanding
	struct FrameTimer {
		CDX11VideoProcessor* p;
		const bool on;
		FrameTimer(CDX11VideoProcessor* p, const bool on) : p(p), on(on) { if (on) { p->StartDebandTimer(); } }
		~FrameTimer() { if (on) { p->StopDebandTimer(); p->CollectDebandTimer(); } }
	} frameTimer(this, m_bAutoProfile && !m_bAbBypass && !m_bSkipDisplayLut);
	if (m_bAutoProfile && !m_bAbBypass && !m_bSkipDisplayLut && (m_SampleCounter - m_PowerCheckSample >= 60u)) {
		m_PowerCheckSample = m_SampleCounter;
		SYSTEM_POWER_STATUS sps = {};
		const bool onBattery = GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0;
		if (onBattery != m_ResolvedProfile.powerSaving) {
			UpdateAutoProfile();
			UpdateTexures();
			UpdatePostScaleTexures();
			SyncSuperRes();
		}
	}
	int rotation = m_iRotation;

	CRect rSrc = srcRect;
	Tex2D_t* pInputTexture = nullptr;

	const UINT numSteps = GetPostScaleSteps();
	const bool bDebandAllowed = !m_bAbBypass && IsDebandActive();

	if (m_D3D11VP.IsReady()) {
		if (!(m_iSwapEffect == SWAPEFFECT_Discard && (m_VendorId == PCIV_AMDATI || m_VendorId == PCIV_INTEL))) {
			const bool bNeedShaderTransform =
				(m_TexConvertOutput.desc.Width != dstRect.Width() || m_TexConvertOutput.desc.Height != dstRect.Height() || m_bFlip
				|| dstRect.left < 0 || dstRect.top < 0 || dstRect.right > m_windowRect.right || dstRect.bottom > m_windowRect.bottom)
				|| (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)); // At least on Nvidia we can sometimes get the "D3D11: Removing Device" error here when HDR Passthrough.
			if (!bNeedShaderTransform && !numSteps && !bDebandAllowed) {
				m_bVPScalingUseShaders = false;
				hr = D3D11VPPass(pRenderTarget, rSrc, dstRect, second);

				return hr;
			}
		}

		CRect rect(0, 0, m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height);
		hr = D3D11VPPass(m_TexConvertOutput.pTexture, rSrc, rect, second);
		pInputTexture = &m_TexConvertOutput;
		rSrc = rect;
		rotation = 0;
	}
	else if (m_PSConvColorData.bEnable) {
		ConvertColorPass(m_TexConvertOutput.pTexture);
		pInputTexture = &m_TexConvertOutput;
		rSrc.SetRect(0, 0, m_TexConvertOutput.desc.Width, m_TexConvertOutput.desc.Height);
	}
	else {
		pInputTexture = &m_TexSrcVideo;
	}

	const bool needActiveArea = (m_bSdrMeasureActive || m_bHdrLocalMeasureActive)
		&& !(m_Dovi.bValid && m_DoviExtensionMetadata.L5.present);
	const bool detectFades = bDebandAllowed && m_iDebandFadeStrength > 0 && m_iDebandFadeStrength != m_iDebandStrength;

	if (m_bAbBypass || m_bSkipDisplayLut) {
		// the normal pass has done the detection for this frame
	}
	else if (detectFades || needActiveArea) {
		// once per received frame: not for the second field, and not when the same frame is drawn again
		// (the window is resized, a screenshot is taken, the video is paused)
		if (!second && m_FadeSampleId != m_SampleCounter) {
			m_FadeSampleId = m_SampleCounter;

			// a fade moves less per frame at a high frame rate: 1 up to 24 fps, 0.5 from 48 fps
			double rateScale = 1.0;
			if (m_rtAvgTimePerFrame > 0) {
				rateScale = std::clamp(m_rtAvgTimePerFrame * 24.0 / UNITS, 0.5, 1.0);
			}
			UpdateFadeDetection(pInputTexture, rSrc, rateScale);
		}
	}
	else if (m_FadeFrame || m_FadeDetector.IsActive()) {
		ResetFadeDetection();
	}

	if (bDebandAllowed) {
		int debandStrength = m_iDebandStrength;

		if (m_bShowStats && !frameTimer.on) {
			StartDebandTimer();
		}

		if (detectFades && m_FadeDetector.IsActive()) {
			debandStrength = m_iDebandFadeStrength;
		}

		if (debandStrength > DEBAND_Off) {
			DebandPass(pInputTexture, rSrc, debandStrength); // on failure the picture continues without debanding
		}

		if (m_bShowStats && !frameTimer.on) {
			StopDebandTimer();
			CollectDebandTimer();
		}
	}

	if (numSteps) {
		UINT step = 0;
		Tex2D_t* pTex = m_TexsPostScale.GetFirstTex();
		ID3D11Texture2D* pRT = pTex->pTexture;

		auto StepSetting = [&]() {
			step++;
			pInputTexture = pTex;
			if (step < numSteps) {
				pTex = m_TexsPostScale.GetNextTex();
				pRT = pTex->pTexture;
			} else {
				pRT = pRenderTarget;
			}
		};

		CRect rect;
		rect.IntersectRect(dstRect, CRect(0, 0, pTex->desc.Width, pTex->desc.Height));

		if (m_D3D11VP.IsReady()) {
			m_bVPScalingUseShaders = rSrc.Width() != dstRect.Width() || rSrc.Height() != dstRect.Height();
		}

		const bool halfOUIsFirst = m_pPSHalfOUtoInterlace && !m_pPSCorrection && !m_pPSHDR10ToneMapping && m_pPostScaleShaders.empty();
		const bool resized = rSrc != dstRect || rotation != 0 || m_bFlip || halfOUIsFirst;
		m_measurePicture = dstRect;
		m_measureRotation = resized ? rotation : 0;
		m_measureFlip = resized && m_bFlip;

		if (resized) {
			hr = ResizeShaderPass(*pInputTexture, pRT, rSrc, dstRect, rotation);
		} else {
			pTex = pInputTexture; // Hmm
		}

		if (m_pPSCorrection) {
			StepSetting();
			const bool bMeasured = m_bSdrMeasureActive && (m_bAbBypass || m_bSkipDisplayLut || MeasureHdrPeak(*pInputTexture, rect, second) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSCorrection, m_pCorrectionConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass && !m_bSkipDisplayLut) {
					ReadHdrMeasureStats();
				}
			}
		}

		if (m_pPSHDR10ToneMapping) {
			StepSetting();

			if (m_pDoViDynamicConstants) {
				m_pDeviceContext->PSSetConstantBuffers(1, 1, &m_pDoViDynamicConstants.p);
			}

			const bool bMeasured = m_bHdrLocalMeasureActive && (m_bAbBypass || m_bSkipDisplayLut || MeasureHdrPeak(*pInputTexture, rect, second) == S_OK);
			if (bMeasured) {
				m_pDeviceContext->PSSetShaderResources(1, 1, &m_pHdrStateSRV.p);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHDR10ToneMapping, m_pHDR10ToneMappingConstants, 0, false);
			if (bMeasured) {
				ID3D11ShaderResourceView* pNullSRV = nullptr;
				m_pDeviceContext->PSSetShaderResources(1, 1, &pNullSRV);
				if (!m_bAbBypass && !m_bSkipDisplayLut) {
					ReadHdrMeasureStats();
				}
			}
		}

		if (m_pPostScaleShaders.size()) {
			static __int64 counter = 0;
			static long start = GetTickCount();

			long stop = GetTickCount();
			long diff = stop - start;
			if (diff >= 10 * 60 * 1000) {
				start = stop;    // reset after 10 min (ps float has its limits in both range and accuracy)
			}

			PS_EXTSHADER_CONSTANTS ConstData = {
				{1.0f / pTex->desc.Width, 1.0f / pTex->desc.Height },
				{(float)pTex->desc.Width, (float)pTex->desc.Height},
				counter++,
				(float)diff / 1000,
				0, 0
			};
			m_pDeviceContext->UpdateSubresource(m_pPostScaleConstants, 0, nullptr, &ConstData, 0, 0);

			for (UINT idx = 0; idx < m_pPostScaleShaders.size(); idx++) {
				StepSetting();
				hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPostScaleShaders[idx].shader, m_pPostScaleConstants, 0, false);
			}
		}

		if (m_pPSHalfOUtoInterlace) {
			DrawSubtitles(pRT);

			StepSetting();
			FLOAT ConstData[] = {
				(float)pTex->desc.Height, 0,
				(float)dstRect.top / pTex->desc.Height, (float)dstRect.bottom / pTex->desc.Height,
			};
			D3D11_MAPPED_SUBRESOURCE mr;
			hr = m_pDeviceContext->Map(m_pHalfOUtoInterlaceConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mr);
			if (SUCCEEDED(hr)) {
				memcpy(mr.pData, &ConstData, sizeof(ConstData));
				m_pDeviceContext->Unmap(m_pHalfOUtoInterlaceConstantBuffer, 0);
			}
			hr = TextureCopyRect(*pInputTexture, pRT, rect, rect, m_pPSHalfOUtoInterlace, m_pHalfOUtoInterlaceConstantBuffer, 0, false);
		}

		if (m_bFinalPass) {
			StepSetting();
			hr = FinalPass(*pTex, pRT, rect, rect);
		}
	}
	else {
		hr = ResizeShaderPass(*pInputTexture, pRenderTarget, rSrc, dstRect, rotation);
	}

	DLogIf(FAILED(hr), L"CDX11VideoProcessor::Process() : failed with error {}", HR2Str(hr));

	return hr;
}

void CDX11VideoProcessor::SetVideoRect(const CRect& videoRect)
{
	m_videoRect = videoRect;
	UpdateAutoProfile();
	UpdateRenderRect();
	if (m_bAutoProfile && m_iTexFormat == TEXFMT_AUTOINT && m_srcParams.cformat != CF_NONE) {
		const bool want16F = NeedsHighPrecisionInternalTex();
		const bool is16F = (m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
		if (want16F != is16F) {
			UpdateTexParams(m_srcParams.CDepth);
			UpdatePostScaleTexures();
		}
	}
	UpdateTexures();
	SyncSuperRes();
}

HRESULT CDX11VideoProcessor::SetWindowRect(const CRect& windowRect)
{
	m_windowRect = windowRect;
	UpdateRenderRect();

	HRESULT hr = S_OK;
	const UINT w = m_windowRect.Width();
	const UINT h = m_windowRect.Height();

	if (m_pDXGISwapChain1 && !m_bExclusiveScreen) {
		hr = m_pDXGISwapChain1->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0);
	}

	UpdateStatsByWindow();

	UpdatePostScaleTexures();

	return hr;
}

HRESULT CDX11VideoProcessor::Reset(bool bDisplayModeChange)
{
	DLog(L"CDX11VideoProcessor::Reset({})", bDisplayModeChange);

	CAutoLock cRendererLock(&m_HDRToggleLock);

	if (bDisplayModeChange) {
		if (m_bDisplayModeChangeAfterHDRToggle) {
			m_bDisplayModeChangeAfterHDRToggle = false;
			return S_OK;
		}
	}

	if ((m_bHdrPassthrough || m_bHdrLocalToneMapping) && SourceIsHDR()) {
		MONITORINFOEXW mi = { sizeof(mi) };
		GetMonitorInfoW(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO*)&mi);
		DisplayConfig_t displayConfig = {};

		if (GetDisplayConfig(mi.szDevice, displayConfig)) {
			const auto bHdrPassthroughSupport = displayConfig.HDRSupported() && displayConfig.HDREnabled();
			if ((bHdrPassthroughSupport && !m_bHdrPassthroughSupport) || (!displayConfig.HDREnabled() && m_bHdrPassthroughSupport)) {
				m_bHDRModeChangeOutside = true;

				if (m_pFilter->m_inputMT.IsValid()) {
					CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
					ReleaseSwapChain();

					if (m_iSwapEffect == SWAPEFFECT_Discard && !displayConfig.HDREnabled()) {
						m_pFilter->Init(true);
					} else {
						Init(m_hWnd, true);
					}
				}
			}
		}
	}

	if (bDisplayModeChange && m_pDevice) {
		const bool prevHdr = m_bHdrDisplayModeEnabled;
		const bool prevAcm = m_bACMEnabled;
		FillDisplayParams();
		if (m_srcParams.cformat != CF_NONE) {
			const bool hdrChanged = (m_bHdrDisplayModeEnabled != prevHdr);
			if (hdrChanged && m_bVPRTXVideoHDR && !SourceIsHDR()) {
				CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
				InitMediaType(&m_pFilter->m_inputMT);
			} else if (m_bAutoProfile || hdrChanged || m_bACMEnabled != prevAcm) {
				CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
				const DXGI_FORMAT prevInternalFmt = m_InternalTexFmt;
				UpdateTexParams(m_srcParams.CDepth);
				if (Preferred10BitOutput() != (m_SwapChainFmt == DXGI_FORMAT_R10G10B10A2_UNORM) && !m_pDXGISwapChain4) {
					InitSwapChain(false);
				}
				if (m_D3D11VP.IsReady() && m_InternalTexFmt != prevInternalFmt) {
					EXECUTE_ASSERT(S_OK == InitializeD3D11VP(m_srcParams, m_srcWidth, m_srcHeight, &m_pFilter->m_inputMT));
				}
				UpdateBitmapShader();
				UpdateTexures();
				UpdatePostScaleTexures();
				SyncSuperRes();
				UpdateStatsStatic();
			}
		}
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetCurentImage(long *pDIBImage)
{
	CheckPointer(m_pDevice, E_ABORT);

	UINT w = m_srcRectWidth;
	UINT h = m_srcRectHeight;
	if (m_srcAnamorphic) {
		w = MulDiv(h, m_srcAspectRatioX, m_srcAspectRatioY);
	}
	if (m_iRotation == 90 || m_iRotation == 270) {
		std::swap(w, h);
	}
	const CRect imageRect(0, 0, w, h);

	const UINT dib_bitdepth = 32;
	const UINT dib_pitch    = CalcDibRowPitch(w, dib_bitdepth);

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)pDIBImage;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = w;
	pBIH->biHeight    = -(LONG)h; // top-down RGB bitmap
	pBIH->biPlanes    = 1;
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biSizeImage = dib_pitch * h;

	HRESULT hr = S_OK;
	CComPtr<ID3D11Texture2D> pRGB32Texture2D;
	D3D11_TEXTURE2D_DESC texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_DefaultRTarget);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D);
	if (FAILED(hr)) {
		return hr;
	}

	const bool bHdrPassthrough = (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping) && (SourceIsHDR() || m_bVPUseRTXVideoHDR));
	const bool bSavedHdrPassthrough = m_bHdrPassthrough;
	const bool bSavedHdrLocalToneMapping = m_bHdrLocalToneMapping;
	const bool bSavedConvertToSdr = m_bConvertToSdr;

	if (bHdrPassthrough) {
		m_pPSHDR10ToneMapping.Release();
		m_pHDR10ToneMappingConstants.Release();
		m_lastHDRParamsConstantBuffer = {};

		if (m_D3D11VP.IsReady()) {
			m_pPSCorrection.Release();

			UINT resId = 0;
			if (m_bVPUseRTXVideoHDR) {
				resId = IDF_PS_11_CONVERT_PQ_TO_SDR;
			} else if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_2084) {
				resId = m_D3D11VP.IsPqSupported() ? IDF_PS_11_CONVERT_PQ_TO_SDR : IDF_PS_11_FIXCONVERT_PQ_TO_SDR;
			} else {
				resId = IDF_PS_11_FIXCONVERT_HLG_TO_SDR;
			}
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, resId));
			SetShaderLuminanceParams();
		} else {
			m_bHdrPassthrough = false;
			m_bHdrLocalToneMapping = false;
			m_bConvertToSdr = true;
			UpdateConvertColorShader();
		}
	}

	const DXGI_FORMAT backupSwapChainFmt = m_SwapChainFmt;
	const auto backupVidRect = m_videoRect;
	const auto backupWndRect = m_windowRect;
	m_SwapChainFmt = DXGI_FORMAT_B8G8R8X8_UNORM;
	m_videoRect  = imageRect;
	m_windowRect = imageRect;
	UpdateTexures();
	UpdatePostScaleTexures();

	auto pSub11CallBack = m_pFilter->m_pSub11CallBack;
	m_pFilter->m_pSub11CallBack = nullptr;

	m_bSkipDisplayLut = true;
	hr = Process(pRGB32Texture2D, m_srcRect, imageRect, false);
	m_bSkipDisplayLut = false;

	m_pFilter->m_pSub11CallBack = pSub11CallBack;

	m_SwapChainFmt = backupSwapChainFmt;
	m_videoRect  = backupVidRect;
	m_windowRect = backupWndRect;

	if (bHdrPassthrough) {
		if (m_D3D11VP.IsReady()) {
			m_pCorrectionConstants.Release();
			m_pPSCorrection.Release();
			m_fLastSdrPeak = -1.0f;

			if (m_srcExFmt.VideoTransferFunction == MFVideoTransFunc_HLG) {
				EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSCorrection, IDF_PS_11_CONVERT_HLG_TO_PQ));
			}
		} else {
			m_bHdrPassthrough = bSavedHdrPassthrough;
			m_bHdrLocalToneMapping = bSavedHdrLocalToneMapping;
			m_bConvertToSdr = bSavedConvertToSdr;
			UpdateConvertColorShader();
		}

		if (m_bHdrPassthroughSupport && m_bHdrLocalToneMapping) {
			EXECUTE_ASSERT(S_OK == CreateHDR10ToneMappingShader());
			DLogIf(m_pPSHDR10ToneMapping, L"CDX11VideoProcessor::InitMediaType() m_pPSHDR10ToneMapping(type: '{}') created", m_iHdrLocalToneMappingType);
		}
	}

	UpdateTexures();
	UpdatePostScaleTexures();

	if (FAILED(hr)) {
		return hr;
	}

	CComPtr<ID3D11Texture2D> pRGB32Texture2D_Shared;
	texdesc = CreateTex2DDesc(DXGI_FORMAT_B8G8R8X8_UNORM, w, h, Tex2D_StagingRead);

	hr = m_pDevice->CreateTexture2D(&texdesc, nullptr, &pRGB32Texture2D_Shared);
	if (FAILED(hr)) {
		return hr;
	}
	m_pDeviceContext->CopyResource(pRGB32Texture2D_Shared, pRGB32Texture2D);

	D3D11_MAPPED_SUBRESOURCE mr = {};
	if (S_OK == m_pDeviceContext->Map(pRGB32Texture2D_Shared, 0, D3D11_MAP_READ, 0, &mr)) {
		CopyPlaneAsIs(h, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mr.pData, mr.RowPitch);
		m_pDeviceContext->Unmap(pRGB32Texture2D_Shared, 0);
	} else {
		return E_FAIL;
	}

	return S_OK;
}

HRESULT CDX11VideoProcessor::GetDisplayedImage(BYTE **ppDib, unsigned* pSize)
{
	if (!m_pDXGISwapChain1 || !m_pDevice || !m_pDeviceContext) {
		return E_ABORT;
	}

	CComPtr<ID3D11Texture2D> pBackBuffer;
	HRESULT hr = m_pDXGISwapChain1->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer));
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	D3D11_TEXTURE2D_DESC desc;
	pBackBuffer->GetDesc(&desc);

	if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && desc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() backbuffer format not supported");
		return E_FAIL;
	}

	D3D11_TEXTURE2D_DESC desc2 = CreateTex2DDesc(desc.Format, desc.Width, desc.Height, Tex2D_StagingRead);
	CComPtr<ID3D11Texture2D> pTexture2DShared;
	hr = m_pDevice->CreateTexture2D(&desc2, nullptr, &pTexture2DShared);
	if (FAILED(hr)) {
		DLog(L"CDX11VideoProcessor::GetDisplayedImage() failed with error {}", HR2Str(hr));
		return hr;
	}

	m_pDeviceContext->CopyResource(pTexture2DShared, pBackBuffer);

	UINT dib_bitdepth;
	CopyFrameDataFn pConvertToDibFunc;
	if (desc2.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
		if (m_bAllowDeepColorBitmaps) {
			dib_bitdepth = 48;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR48;
		} else {
			dib_bitdepth = 32;
			pConvertToDibFunc = ConvertR10G10B10A2toBGR32;
		}
	} else {
		dib_bitdepth = 32;
		pConvertToDibFunc = CopyPlaneAsIs;
	}
	const UINT dib_pitch    = CalcDibRowPitch(desc.Width, dib_bitdepth);
	const UINT dib_size     = dib_pitch * desc.Height;

	*pSize = sizeof(BITMAPINFOHEADER) + dib_size;
	BYTE* p = (BYTE*)LocalAlloc(LMEM_FIXED, *pSize); // only this allocator can be used
	if (!p) {
		return E_OUTOFMEMORY;
	}

	BITMAPINFOHEADER* pBIH = (BITMAPINFOHEADER*)p;
	ZeroMemory(pBIH, sizeof(BITMAPINFOHEADER));
	pBIH->biSize      = sizeof(BITMAPINFOHEADER);
	pBIH->biWidth     = desc.Width;
	pBIH->biHeight    = -(LONG)desc.Height; // top-down RGB bitmap
	pBIH->biBitCount  = dib_bitdepth;
	pBIH->biPlanes    = 1;
	pBIH->biSizeImage = dib_size;

	D3D11_MAPPED_SUBRESOURCE mappedResource = {};
	hr = m_pDeviceContext->Map(pTexture2DShared, 0, D3D11_MAP_READ, 0, &mappedResource);
	if (SUCCEEDED(hr)) {
		pConvertToDibFunc(desc.Height, (BYTE*)(pBIH + 1), dib_pitch, (BYTE*)mappedResource.pData, mappedResource.RowPitch);
		m_pDeviceContext->Unmap(pTexture2DShared, 0);
		*ppDib = p;
	} else {
		LocalFree(p);
	}

	return hr;
}

HRESULT CDX11VideoProcessor::GetVPInfo(std::wstring& str)
{
	str = L"DirectX 11";
	str += std::format(L"\nGraphics adapter: {}", m_strAdapterDescription);
	str.append(L"\nVideoProcessor  : ");
	if (m_D3D11VP.IsReady()) {
		D3D11_VIDEO_PROCESSOR_CAPS caps;
		UINT rateConvIndex;
		D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rateConvCaps;
		m_D3D11VP.GetVPParams(caps, rateConvIndex, rateConvCaps);

		str += std::format(L"D3D11, RateConversion_{}", rateConvIndex);

		str.append(L"\nDeinterlaceTech.:");
		if (rateConvCaps.ProcessorCaps) {
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BLEND)               str.append(L" Blend,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_BOB)                 str.append(L" Bob,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_ADAPTIVE)            str.append(L" Adaptive,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_DEINTERLACE_MOTION_COMPENSATION) str.append(L" Motion Compensation,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_INVERSE_TELECINE)                str.append(L" Inverse Telecine,");
			if (rateConvCaps.ProcessorCaps & D3D11_VIDEO_PROCESSOR_PROCESSOR_CAPS_FRAME_RATE_CONVERSION)           str.append(L" Frame Rate Conversion");
		} else {
			str.append(L" none");
		}
		str_trim_end(str, ',');
		str += std::format(L"\nReference Frames: Past {}, Future {}", rateConvCaps.PastFrames, rateConvCaps.FutureFrames);
	} else {
		str.append(L"Shaders");
	}

	str.append(m_strStatsDispInfo);

	if (m_pPostScaleShaders.size()) {
		str.append(L"\n\nPost scale pixel shaders:");
		for (const auto& pshader : m_pPostScaleShaders) {
			str += std::format(L"\n  {}", pshader.name);
		}
	}

#ifdef _DEBUG
	str.append(L"\n\nDEBUG info:");
	str += std::format(L"\nSource tex size: {}x{}", m_srcWidth, m_srcHeight);
	str += std::format(L"\nSource rect    : {},{},{},{} - {}x{}", m_srcRect.left, m_srcRect.top, m_srcRect.right, m_srcRect.bottom, m_srcRect.Width(), m_srcRect.Height());
	str += std::format(L"\nVideo rect     : {},{},{},{} - {}x{}", m_videoRect.left, m_videoRect.top, m_videoRect.right, m_videoRect.bottom, m_videoRect.Width(), m_videoRect.Height());
	str += std::format(L"\nWindow rect    : {},{},{},{} - {}x{}", m_windowRect.left, m_windowRect.top, m_windowRect.right, m_windowRect.bottom, m_windowRect.Width(), m_windowRect.Height());

	if (m_pDevice) {
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsYUV = {
			{ DXGI_FORMAT_NV12,               0 },
			{ DXGI_FORMAT_P010,               0 },
			{ DXGI_FORMAT_P016,               0 },
			{ DXGI_FORMAT_YUY2,               0 },
			{ DXGI_FORMAT_Y210,               0 },
			{ DXGI_FORMAT_Y216,               0 },
			{ DXGI_FORMAT_AYUV,               0 },
			{ DXGI_FORMAT_Y410,               0 },
			{ DXGI_FORMAT_Y416,               0 },
		};
		std::vector<std::pair<const DXGI_FORMAT, UINT>> formatsRGB = {
			{ DXGI_FORMAT_B8G8R8X8_UNORM,     0 },
			{ DXGI_FORMAT_B8G8R8A8_UNORM,     0 },
			{ DXGI_FORMAT_R10G10B10A2_UNORM,  0 },
			{ DXGI_FORMAT_R16G16B16A16_UNORM, 0 },
		};
		for (auto& [format, formatSupport] : formatsYUV) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}
		for (auto& [format, formatSupport] : formatsRGB) {
			m_pDevice->CheckFormatSupport(format, &formatSupport);
		}

		int count = 0;
		str += L"\nD3D11 VP input formats  :";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & D3D11_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}

		count = 0;
		str += L"\nShader Texture2D formats:";
		for (const auto& [format, formatSupport] : formatsYUV) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D|D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
				count++;
			}
		}
		if (count) {
			str += L"\n ";
		}
		for (const auto& [format, formatSupport] : formatsRGB) {
			if (formatSupport & (D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) {
				str.append(L" ");
				str.append(DXGIFormatToString(format));
			}
		}
	}
#endif

	return S_OK;
}

void CDX11VideoProcessor::Configure(const Settings_t& config)
{
	bool changeWindow            = false;
	bool changeDevice            = false;
	bool changeVP                = false;
	bool changeHDR               = false;
	bool changeTextures          = false;
	bool changeConvertShader     = false;
	bool changeBitmapShader      = false;
	bool changeUpscalingShader   = false;
	bool changeDowndcalingShader = false;
	bool changeNumTextures       = false;
	bool changeResizeStats       = false;
	bool changeSuperRes          = false;
	bool changeRTXVideoHDR       = false;
	bool changeLuminanceParams   = false;

	// settings that do not require preparation
	m_bShowStats           = config.bShowStats;
	m_bDeintDouble         = config.bDeintDouble;
	if (config.bInterpolateAt50pct != m_bInterpolateAt50pct) {
		m_bInterpolateAt50pct = config.bInterpolateAt50pct;
		UpdateScalingStrings();
	}
	m_bVBlankBeforePresent = config.bVBlankBeforePresent;
	m_bAdjustPresentTime   = config.bAdjustPresentTime;
	m_bDeintBlend          = config.bDeintBlend;

	// checking what needs to be changed

	if (config.iResizeStats != m_iResizeStats) {
		m_iResizeStats = config.iResizeStats;
		changeResizeStats = true;
	}

	if (config.iTexFormat != m_iTexFormat) {
		m_iTexFormat = config.iTexFormat;
		changeTextures = true;
	}

	if (m_srcParams.cformat == CF_NV12) {
		changeVP = config.VPFmts.bNV12 != m_VPFormats.bNV12;
	}
	else if (m_srcParams.cformat == CF_P010 || m_srcParams.cformat == CF_P016) {
		changeVP = config.VPFmts.bP01x != m_VPFormats.bP01x;
	}
	else if (m_srcParams.cformat == CF_YUY2) {
		changeVP = config.VPFmts.bYUY2 != m_VPFormats.bYUY2;
	}
	else {
		changeVP = config.VPFmts.bOther != m_VPFormats.bOther;
	}
	m_VPFormats = config.VPFmts;

	if (config.iVPDeinterlacing != m_iVPDeinterlacing) {
		m_iVPDeinterlacing = config.iVPDeinterlacing;
		if (m_bInterlaced) {
			changeVP = true;
		}
	}

	if (config.bVPScaling != m_bVPScaling) {
		m_bVPScaling = config.bVPScaling;
		changeTextures = true;
		changeVP = true; // temporary solution
	}

	if (config.iSaturationMode != m_iSaturationMode) {
		m_iSaturationMode = config.iSaturationMode;
		if (m_Dovi.bValid) {
			changeConvertShader = true; // already on the shader video processor, changeVP is ignored for Dolby Vision
		} else {
			changeVP = true; // the linear-light mode needs the shader video processor
		}
	}

	// the debanding needs the shader video processor, so switching it on or off re-initialises the media type
	if ((config.iDebandStrength > DEBAND_Off || config.iDebandFadeStrength > 0) != (m_iDebandStrength > DEBAND_Off || m_iDebandFadeStrength > 0)) {
		changeVP = true;
	}
	m_iDebandStrength     = config.iDebandStrength; // other changes take effect on the next rendered frame
	m_iDebandFadeStrength = config.iDebandFadeStrength;

	if (config.iChromaScaling != m_iChromaScaling) {
		m_iChromaScaling = config.iChromaScaling;
		changeConvertShader = m_PSConvColorData.bEnable && (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422);
	}

	if (config.iHdrOsdBrightness != m_iHdrOsdBrightness) {
		m_iHdrOsdBrightness = config.iHdrOsdBrightness;
		changeBitmapShader = true;
	}

	if (config.iUpscaling != m_iUpscaling) {
		m_iUpscaling = config.iUpscaling;
		changeUpscalingShader = true;
	}
	if (config.iDownscaling != m_iDownscaling) {
		m_iDownscaling = config.iDownscaling;
		changeDowndcalingShader = true;
	}

	if (config.bUseDither != m_bUseDither) {
		m_bUseDither = config.bUseDither;
		changeNumTextures = m_InternalTexFmt != DXGI_FORMAT_B8G8R8A8_UNORM;
	}
	m_bAntiRinging = config.bAntiRinging;
	if (config.bLinearDownscale != m_bLinearDownscale || config.bSigmoidalUpscale != m_bSigmoidalUpscale) {
		m_bLinearDownscale = config.bLinearDownscale;
		m_bSigmoidalUpscale = config.bSigmoidalUpscale;
		if (m_iTexFormat == TEXFMT_AUTOINT) {
			changeTextures = true;
		}
	}
	if (config.bAutoProfile != m_bAutoProfile || config.bAutoProfileBt1886 != m_bAutoProfileBt1886) {
		const bool turnedOn = config.bAutoProfile && !m_bAutoProfile;
		m_bAutoProfile = config.bAutoProfile;
		m_bAutoProfileBt1886 = config.bAutoProfileBt1886;
		if (turnedOn) {
			m_GpuGovernor.Reset();
		}
		UpdateAutoProfile();
		changeVP = true;
		changeConvertShader = true;
		changeTextures = true;
		changeNumTextures = true;
	}
	const bool prevFinalFx = HasFinalPassEffects();
	m_fFilmGrainStrength = std::clamp(config.fFilmGrainStrength, 0.0f, 0.05f);
	m_fAbSplitX          = std::clamp(config.fAbSplitX, 0.0f, 1.0f);
	m_fCasSharpness      = std::clamp(config.fCasSharpness, 0.0f, 1.0f);
	if (m_sLut3DPath != config.sLut3DPath) {
		m_sLut3DPath = config.sLut3DPath;
		LoadLut3DFile(m_sLut3DPath);
		changeNumTextures = true; // also lets the display LUT come back or go away
	}
	if (HasFinalPassEffects() != prevFinalFx) {
		changeNumTextures = true;
	}

	if (config.iSwapEffect != m_iSwapEffect) {
		m_iSwapEffect = config.iSwapEffect;
		changeWindow = !m_pFilter->m_bExclusiveScreen;
	}

	if (config.bHdrPreferDoVi != m_bHdrPreferDoVi) {
		if (m_Dovi.bValid && !config.bHdrPreferDoVi && SourceIsHDR10orHLG()) {
			m_Dovi = {};
			m_DoviExtensionMetadata = {};
			changeVP = true;
		}
		m_bHdrPreferDoVi = config.bHdrPreferDoVi;
	}

	if (config.bHdrPassthrough != m_bHdrPassthrough) {
		m_bHdrPassthrough = config.bHdrPassthrough;
		changeHDR = true;
	}

	if (config.bHdrLocalToneMapping != m_bHdrLocalToneMapping ||
			config.iHdrLocalToneMappingType != m_iHdrLocalToneMappingType ||
			config.bHdrLocalMeasurePeak != m_bHdrLocalMeasurePeak ||
			config.iHdrDoviToneMappingType != m_iHdrDoviToneMappingType) {
		m_bHdrLocalToneMapping = config.bHdrLocalToneMapping;
		m_iHdrLocalToneMappingType = config.iHdrLocalToneMappingType;
		m_bHdrLocalMeasurePeak = config.bHdrLocalMeasurePeak;
		m_iHdrDoviToneMappingType = config.iHdrDoviToneMappingType;
		changeHDR = true;
	}

	if (config.iHdrDisplayMaxNits != m_iHdrDisplayMaxNits) {
		m_iHdrDisplayMaxNits = config.iHdrDisplayMaxNits;
		//changeHDR = true;
	}

	if (config.iHdrToggleDisplay != m_iHdrToggleDisplay) {
		if (config.iHdrToggleDisplay == HDRTD_Disabled || m_iHdrToggleDisplay == HDRTD_Disabled) {
			changeHDR = true;
		}
		m_iHdrToggleDisplay = config.iHdrToggleDisplay;
	}

	if ((config.iSdrToneMappingType != SDRTM_Fixed) != m_bSdrToneMapping) {
		m_bSdrToneMapping = config.iSdrToneMappingType != SDRTM_Fixed;
		changeHDR = true; // the conversion shader carries the curve
	}
	if ((config.iSdrToneMappingType == SDRTM_Measured) != m_bSdrMeasurePeak) {
		m_bSdrMeasurePeak = config.iSdrToneMappingType == SDRTM_Measured;
		changeHDR = true; // picks the measuring variant of the conversion shader, or not
	}
	// read every frame by the measurement, so nothing needs rebuilding
	m_iSdrPeakWindowMs = config.iSdrPeakWindowMs;
	m_iSdrPeakFloorNits = config.iSdrPeakFloorNits;
	m_bSdrPeakSceneCuts = config.bSdrPeakSceneCuts;

	if (config.bConvertToSdr != m_bConvertToSdr) {
		m_bConvertToSdr = config.bConvertToSdr;
		if (SourceIsHDR()) {
			if (m_D3D11VP.IsReady()) {
				changeNumTextures = true;
				changeVP = true; // temporary solution
			} else {
				changeConvertShader = true;
			}
		}
	}

	if (config.iVPSuperRes != m_iVPSuperRes) {
		m_iVPSuperRes = config.iVPSuperRes;
		changeSuperRes = true;
	}

	if (config.bVPRTXVideoHDR != m_bVPRTXVideoHDR) {
		m_bVPRTXVideoHDR = config.bVPRTXVideoHDR;
		changeRTXVideoHDR = true;
	}

	if (config.iSDRDisplayNits != m_iSDRDisplayNits) {
		m_iSDRDisplayNits = config.iSDRDisplayNits;
		if (SourceIsHDR()) {
			changeLuminanceParams = true;
		}
	}

	if (!m_pFilter->GetActive()) {
		return;
	}

	// apply new settings

	if (changeWindow) {
		ReleaseSwapChain();
		EXECUTE_ASSERT(S_OK == m_pFilter->Init(true));

		if (changeHDR && (SourceIsHDR10orHLG() || m_Dovi.bValid || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) || m_iHdrToggleDisplay) {
			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);
		}
		return;
	}

	if (changeHDR) {
		if (SourceIsHDR10orHLG() || m_Dovi.bValid || m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR || m_iHdrToggleDisplay) {
			if (m_iSwapEffect == SWAPEFFECT_Discard) {
				ReleaseSwapChain();
				m_pFilter->Init(true);
			}

			m_srcVideoTransferFunction = 0;
			InitMediaType(&m_pFilter->m_inputMT);

			return;
		}
	}

	if (!m_Dovi.bValid && NeedsShaderVPForFeatures() != m_bShaderVPWanted) {
		changeVP = true;
	}

	if (m_Dovi.bValid) {
		changeVP = false;
	}
	if (changeVP) {
		InitMediaType(&m_pFilter->m_inputMT);
		if (m_bVPUseRTXVideoHDR || m_bVPRTXVideoHDR) {
			InitSwapChain(false);
		}

		return; // need some test
	}

	if (changeRTXVideoHDR) {
		InitMediaType(&m_pFilter->m_inputMT);

		return;
	}

	// changes that do not require a global rebuild of the video processor

	if (changeTextures) {
		UpdateTexParams(m_srcParams.CDepth);
		if (m_D3D11VP.IsReady()) {
			// update m_D3D11OutputFmt
			EXECUTE_ASSERT(S_OK == InitializeD3D11VP(m_srcParams, m_srcWidth, m_srcHeight, &m_pFilter->m_inputMT));
		}
		UpdateTexures();
		UpdatePostScaleTexures();
	}

	if (changeConvertShader) {
		UpdateConvertColorShader();
	}

	if (changeBitmapShader) {
		UpdateBitmapShader();
	}

	if (changeUpscalingShader) {
		UpdateUpscalingShaders();
	}
	if (changeDowndcalingShader) {
		UpdateDownscalingShaders();
	}

	if (changeLuminanceParams) {
		SetShaderLuminanceParams();
	}

	if (changeNumTextures) {
		UpdatePostScaleTexures();
	}

	if (changeResizeStats) {
		UpdateStatsByWindow();
		UpdateStatsByDisplay();
	}

	if (changeSuperRes) {
		if (m_bAutoProfile) {
			UpdateAutoProfile();
			UpdateTexParams(m_srcParams.CDepth);
			UpdateTexures();
			UpdatePostScaleTexures();
		}
		m_iAppliedSuperRes = -1;
		SyncSuperRes();
	}

	UpdateStatsStatic();
}

void CDX11VideoProcessor::SetRotation(int value)
{
	m_iRotation = value;
	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.SetRotation(static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(value / 90));
		UpdateTexures();
	}
	UpdateAutoProfile();
	UpdateScalingStrings();
}

void CDX11VideoProcessor::SetStereo3dTransform(int value)
{
	m_iStereo3dTransform = value;

	if (m_iStereo3dTransform == 1) {
		if (!m_pPSHalfOUtoInterlace) {
			EXECUTE_ASSERT(S_OK == CreatePShaderFromResource(&m_pPSHalfOUtoInterlace, IDF_PS_11_HALFOU_TO_INTERLACE));
		}
	}
	else {
		m_pPSHalfOUtoInterlace.Release();
	}
}

void CDX11VideoProcessor::Flush()
{
	if (m_D3D11VP.IsReady()) {
		m_D3D11VP.ResetFrameOrder();
	}

	m_rtStart = 0;
	ResetFadeDetection();
	ResetHdrMeasureState();

	m_DoviExtensionMetadata = {};
	m_lastDoViDynamicConstantsBuffer = {};
#ifndef NDEBUG
	UpdateStatsStatic();
#endif
}

void CDX11VideoProcessor::ResetMetadata(bool resetDovi)
{
	m_hdr10 = {};
	m_lastHdr10 = {};
	if (resetDovi) {
		m_Dovi = {};
	}
	m_DoviExtensionMetadata = {};
	m_DoviMaxMasteringLuminance = 0;
	m_DoviMinMasteringLuminance = 0;
	m_DoviMaxContentLightLevel = 0;
	m_DoviMaxFrameAverageLightLevel = 0;
	m_lastHDRParamsConstantBuffer = {};
	m_lastDoViDynamicConstantsBuffer = {};
	m_fLastSdrPeak = -1.0f;
	m_GpuGovernor.Reset();
	ResetHdrMeasureState();
}

void CDX11VideoProcessor::ClearPreScaleShaders()
{
	for (auto& pExtShader : m_pPreScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPreScaleShaders.clear();
	DLog(L"CDX11VideoProcessor::ClearPreScaleShaders().");
}


void CDX11VideoProcessor::ClearPostScaleShaders()
{
	for (auto& pExtShader : m_pPostScaleShaders) {
		pExtShader.shader.Release();
	}
	m_pPostScaleShaders.clear();
	//UpdateStatsPostProc();
	DLog(L"CDX11VideoProcessor::ClearPostScaleShaders().");
}

HRESULT CDX11VideoProcessor::AddPreScaleShader(const std::wstring& name, const std::string& srcCode)
{
#ifdef _DEBUG
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPreScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPreScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPreScaleShaders.back().name = name;
			//UpdatePreScaleTexures(); //TODO
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPreScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPreScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	if (S_OK == hr && m_D3D11VP.IsReady() && m_bVPScaling) {
		return S_FALSE;
	}

	return hr;
#else
	return E_NOTIMPL;
#endif
}

HRESULT CDX11VideoProcessor::AddPostScaleShader(const std::wstring& name, const std::string& srcCode)
{
	if (!m_pDevice) {
		return E_ABORT;
	}

	ID3DBlob* pShaderCode = nullptr;
	HRESULT hr = CompileShader(srcCode, nullptr, "ps_4_0", &pShaderCode);
	if (S_OK == hr) {
		m_pPostScaleShaders.emplace_back();
		hr = m_pDevice->CreatePixelShader(pShaderCode->GetBufferPointer(), pShaderCode->GetBufferSize(), nullptr, &m_pPostScaleShaders.back().shader);
		if (S_OK == hr) {
			m_pPostScaleShaders.back().name = name;
			UpdatePostScaleTexures();
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : \"{}\" pixel shader added successfully.", name);
		}
		else {
			DLog(L"CDX11VideoProcessor::AddPostScaleShader() : create pixel shader \"{}\" FAILED!", name);
			m_pPostScaleShaders.pop_back();
		}
		pShaderCode->Release();
	}

	return hr;
}

ISubPicAllocator* CDX11VideoProcessor::GetSubPicAllocator()
{
	if (!m_pSubPicAllocator && m_pDevice) {
		m_pSubPicAllocator = new CDX11SubPicAllocator(m_pDevice, { 1280, 720 });
	}
	return m_pSubPicAllocator;
}

void CDX11VideoProcessor::UpdateStatsPresent()
{
	DXGI_SWAP_CHAIN_DESC1 swapchain_desc;
	if (m_pDXGISwapChain1 && S_OK == m_pDXGISwapChain1->GetDesc1(&swapchain_desc)) {
		m_strStatsPresent.assign(L"\nPresentation  : ");
		switch (swapchain_desc.SwapEffect) {
		case DXGI_SWAP_EFFECT_DISCARD:
			m_strStatsPresent.append(L"Discard");
			break;
		case DXGI_SWAP_EFFECT_SEQUENTIAL:
			m_strStatsPresent.append(L"Sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL:
			m_strStatsPresent.append(L"Flip sequential");
			break;
		case DXGI_SWAP_EFFECT_FLIP_DISCARD:
			m_strStatsPresent.append(L"Flip discard");
			break;
		}
		m_strStatsPresent.append(L", ");
		m_strStatsPresent.append(DXGIFormatToString(swapchain_desc.Format));

		if ((m_bVBlankBeforePresent && m_pDXGIOutput) || m_bAdjustPresentTime) {
			m_strStatsPresent.append(L"\nFrame sync    :");
			if (m_bVBlankBeforePresent && m_pDXGIOutput) {
				m_strStatsPresent.append(L" wait VBlank");
			}
			if (m_bAdjustPresentTime) {
				if (m_strStatsPresent.back() != ':') {
					m_strStatsPresent += ',';
				}
				m_strStatsPresent.append(L" adjust present time");
			}
		}
	}
}

void CDX11VideoProcessor::UpdateStatsStatic()
{
	if (!m_bShowStats) {
		return;
	}

	if (m_srcParams.cformat) {
		m_strStatsHeader = std::format(L"MPC VR {}, Direct3D 11, Windows {}", _CRT_WIDE(VERSION_STR), GetWindowsVersion());

		UpdateStatsInputFmt();

		m_strStatsVProc.assign(L"\nVideoProcessor: ");
		if (m_D3D11VP.IsReady()) {
			m_strStatsVProc += std::format(L"D3D11 VP, output to {}", DXGIFormatToString(m_D3D11OutputFmt));
		} else {
			m_strStatsVProc.append(L"Shaders");
			if (m_srcParams.Subsampling == 420 || m_srcParams.Subsampling == 422) {
				m_strStatsVProc.append(L", Chroma scaling: ");
				switch (m_iChromaScaling) {
				case CHROMA_Nearest:
					m_strStatsVProc.append(L"Nearest-neighbor");
					break;
				case CHROMA_Bilinear:
					m_strStatsVProc.append(L"Bilinear");
					break;
				case CHROMA_CatmullRom:
					m_strStatsVProc.append(L"Catmull-Rom");
					break;
				}
			}
		}
		m_strStatsVProc += std::format(L"\nInternalFormat: {}", DXGIFormatToString(m_InternalTexFmt));

		if (SourceIsHDR() || m_bVPUseRTXVideoHDR) {
			m_strStatsHDR.assign(L"\nHDR processing: ");
			if (m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping)) {
				if (m_bHdrPassthrough || m_bVPUseRTXVideoHDR) {
					m_strStatsHDR.append(L"Passthrough");
				} else if (m_bHdrLocalToneMapping) {
					m_strStatsHDR.append(L"Local tone mapping:");
					switch (HdrLocalToneMappingType()) {
						case 1:
							m_strStatsHDR.append(L" ACES");
							break;
						case 2:
							m_strStatsHDR.append(L" Reinhard");
							break;
						case 3:
							m_strStatsHDR.append(L" Habel");
							break;
						case 4:
							m_strStatsHDR.append(L" Mobius");
							break;
						case 5:
							m_strStatsHDR.append(L" BT2390");
							break;
						case 6:
							m_strStatsHDR.append(L" ST 2094-10");
							break;
						case 7:
							m_strStatsHDR.append(L" Spline");
							break;
						default:
							break;
					}
					if (m_bHdrLocalMeasureActive) {
						m_strStatsHDR.append(L", measured");
					}
					m_strStatsHDR.append(std::format(L"\n Display Max Nits: {} nits", EffectiveHdrMaxNits()));
				}
				if (m_bVPUseRTXVideoHDR) {
					m_strStatsHDR.append(L", RTX Video HDR*");
				}
				if (m_bHdrLocalToneMapping && m_DoviExtensionMetadata.L1.present) {
					m_strStatsHDR += std::format(L", {} nits", m_DoviExtensionMetadata.L1.max_pq);
#ifndef NDEBUG
					if (m_DoviExtensionMetadata.L1.present || m_DoviExtensionMetadata.L2.present) {
						m_strStatsHDR.append(L"\n Dolby Vision metadata:");

						if (m_DoviExtensionMetadata.L1.present) {
							m_strStatsHDR.append(std::format(L"\n  L1: min/max/avg pq : {}/{}/{}",
															 m_DoviExtensionMetadata.L1.min_pq,
															 m_DoviExtensionMetadata.L1.max_pq,
															 m_DoviExtensionMetadata.L1.avg_pq));
						}

						if (m_DoviExtensionMetadata.L2.present) {
							m_strStatsHDR.append(
								std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
											m_DoviExtensionMetadata.L2.trim_slope,
											m_DoviExtensionMetadata.L2.trim_offset,
											m_DoviExtensionMetadata.L2.trim_power,
											m_DoviExtensionMetadata.L2.trim_saturation_gain,
											m_DoviExtensionMetadata.L2.trim_chroma_weight));
						}
					}
#endif
				} else if (m_lastHdr10.bValid) {
					if (m_bHdrLocalToneMapping) {
						m_strStatsHDR += std::format(L"\n HDR10 metadata  : Max Luminance: {}", m_lastHdr10.hdr10.MaxMasteringLuminance);
						if (m_lastHdr10.hdr10.MaxContentLightLevel) {
							m_strStatsHDR += std::format(L", MaxCLL: {}", m_lastHdr10.hdr10.MaxContentLightLevel);
						}
						m_strStatsHDR += L" nits";
					} else {
						m_strStatsHDR += std::format(L", {} nits", m_lastHdr10.hdr10.MaxMasteringLuminance);
					}
				}
			} else if (m_bConvertToSdr) {
				m_strStatsHDR.append(L"Convert to SDR");
#ifndef NDEBUG
				if (m_DoviExtensionMetadata.L2.present) {
					m_strStatsHDR.append(L"\n Dolby Vision metadata:");
					m_strStatsHDR.append(
						std::format(L"\n  L2: trim_slope: {:.2f}\n      trim_offset: {:.2f}\n      trim_power: {:.2f}\n      trim_saturation_gain: {:.2f}\n      trim_chroma_weight: {:.2f}",
									m_DoviExtensionMetadata.L2.trim_slope,
									m_DoviExtensionMetadata.L2.trim_offset,
									m_DoviExtensionMetadata.L2.trim_power,
									m_DoviExtensionMetadata.L2.trim_saturation_gain,
									m_DoviExtensionMetadata.L2.trim_chroma_weight));
				}
#endif
			} else {
				m_strStatsHDR.append(L"Not used");
			}
		} else {
			m_strStatsHDR.clear();
		}

		UpdateStatsPresent();
	}
	else {
		m_strStatsHeader = L"Error";
		m_strStatsVProc.clear();
		m_strStatsInputFmt.clear();
		//m_strStatsPostProc.clear();
		m_strStatsHDR.clear();
		m_strStatsPresent.clear();
	}
}

/*
void CDX11VideoProcessor::UpdateStatsPostProc()
{
	if (m_strCorrection || m_pPostScaleShaders.size() || m_bFinalPass) {
		m_strStatsPostProc.assign(L"\nPostProcessing:");
		if (m_strCorrection) {
			m_strStatsPostProc += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			m_strStatsPostProc += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (m_bFinalPass) {
			m_strStatsPostProc.append(L" dither");
		}
		str_trim_end(m_strStatsPostProc, ',');
	}
	else {
		m_strStatsPostProc.clear();
	}
}
*/

HRESULT CDX11VideoProcessor::DrawStats(ID3D11Texture2D* pRenderTarget)
{
	if (m_windowRect.IsRectEmpty()) {
		return E_ABORT;
	}

	std::wstring str;
	str.reserve(700);
	str.assign(m_strStatsHeader);
	str.append(m_strStatsDispInfo);
	str += std::format(L"\nGraph. Adapter: {}", m_strAdapterDescription);

	wchar_t frametype = (m_SampleFormat != D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE) ? 'i' : 'p';
	str += std::format(
		L"\nFrame rate    : {:7.3f}{},{:7.3f}",
		m_pFilter->m_FrameStats.GetAverageFps(),
		frametype,
		m_pFilter->m_DrawStats.GetAverageFps()
	);

	str.append(m_strStatsInputFmt);
	if (m_Dovi.bValid && m_Dovi.bHasMMR) {
		str.append(L", MMR");
	}
	str.append(m_strStatsVProc);

	const UINT dstW = m_videoRect.Width();
	const UINT dstH = m_videoRect.Height();
	if (m_iRotation) {
		str += std::format(L"\nScaling       : {}x{} r{}\u00B0> {}x{}", m_srcRectWidth, m_srcRectHeight, m_iRotation, dstW, dstH);
	} else {
		str += std::format(L"\nScaling       : {}x{} -> {}x{}", m_srcRectWidth, m_srcRectHeight, dstW, dstH);
	}
	if (m_srcRectWidth != dstW || m_srcRectHeight != dstH) {
		if (m_D3D11VP.IsReady() && EffectiveVPScaling() && !m_bVPScalingUseShaders) {
			str.append(L" D3D11");
			if (m_bVPUseSuperRes && m_srcRectWidth < dstW && m_srcRectHeight < dstH) {
				str.append(L" SuperResolution*");
			}
		} else {
			str += L' ';
			if (m_strShaderX) {
				str.append(m_strShaderX);
				if (m_strShaderY && m_strShaderY != m_strShaderX) {
					str += L'/';
					str.append(m_strShaderY);
				}
			} else if (m_strShaderY) {
				str.append(m_strShaderY);
			}
		}
	}

	const bool showUserLut = (m_pLut3DSRV && IsLut3DAllowed());
	const bool showCas = AllowSdrPostFx() && m_fCasSharpness > 0.0f;
	const bool showGrain = AllowSdrPostFx() && m_fFilmGrainStrength > 0.0f;
	if (m_strCorrection || m_pPostScaleShaders.size() || m_bDitherUsed || m_strDisplayLut || showUserLut || showCas || showGrain) {
		str.append(L"\nPostProcessing:");
		if (m_strCorrection) {
			str += std::format(L" {},", m_strCorrection);
		}
		if (m_pPostScaleShaders.size()) {
			str += std::format(L" shaders[{}],", m_pPostScaleShaders.size());
		}
		if (showCas) {
			str += std::format(L" CAS ({:.0f}%),", m_fCasSharpness * 100.0f);
		}
		if (showUserLut) {
			str.append(L" 3D LUT,");
		} else if (m_strDisplayLut) {
			str += std::format(L" LUT ({}),", m_strDisplayLut);
		}
		if (showGrain) {
			str.append(L" grain,");
		}
		if (m_bDitherUsed) {
			str.append(L" dither");
		}
		str_trim_end(str, ',');
	}
	if (m_iDebandStrength > DEBAND_Off || m_iDebandFadeStrength > 0) {
		static const wchar_t* const names[] = { L"Off", L"Low", L"Medium", L"High" };
		str += std::format(L"\nDebanding     : {}", names[std::clamp(m_iDebandStrength, 0, 3)]);
		if (m_iDebandFadeStrength > 0 && m_iDebandFadeStrength != m_iDebandStrength) {
			str += std::format(L", fades {}", names[std::clamp(m_iDebandFadeStrength, 0, 3)]);
			if (m_FadeDetector.IsActive()) {
				str.append(L" [fade detected]");
			}
		}
		if (!IsDebandActive()) {
			str.append(L" (not used for this video)");
		}
		else if (m_DebandTimed && !m_bAutoProfile) {
			str += std::format(L", GPU {:.2f} ms", m_DebandGpuMs);
		}
	}
	if (m_bAutoProfile && m_DebandTimed) {
		str += std::format(L"\nAuto profile  : GPU {:.2f} ms ({}), tier {}",
			m_DebandGpuMs,
			m_ResolvedProfile.powerSaving ? L"battery" : (EffectiveVPScaling() ? L"D3D11 VP" : L"shader pipeline"),
			m_GpuGovernor.Tier());
	}
	str.append(m_strStatsHDR);
	if ((m_bSdrMeasureActive || m_bHdrLocalMeasureActive) && m_fHdrMeasuredPeakNits > 0.0f) {
		// the SDR shader keeps the peak above the display's own, so show what it actually used
		const float usedNits = m_bSdrMeasureActive
			? std::clamp(m_fHdrSmoothedPeakNits, static_cast<float>(m_iSDRDisplayNits) + 1.0f, 10000.0f)
			: std::clamp(m_fHdrSmoothedPeakNits, 10.1f, 10000.0f);
		str += std::format(L"\nHDR measured  : frame peak {:.0f}, used {:.0f} nits", m_fHdrMeasuredPeakNits, usedNits);
	}
	else if (m_bSdrMeasurePeak && m_bConvertToSdr && SourceIsHDR10orHLG() && !IsHdrPassthroughActive() && !m_bSdrMeasureActive) {
		str.append(L"\nHDR measured  : metadata fallback (shader VP)");
	}
	str.append(m_strStatsPresent);

	str += std::format(L"\nFrames        : {:5}, skipped: {}/{}, failed: {}",
		m_pFilter->m_FrameStats.GetFrames(), m_pFilter->m_DrawStats.m_dropped, m_RenderStats.dropped2, m_RenderStats.failed);

	str += std::format(L"\nTimes(ms)     : Copy{:3}, Paint{:3}, Present{:3}",
		m_RenderStats.copyticks    * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.paintticks   * 1000 / GetPreciseTicksPerSecondI(),
		m_RenderStats.presentticks * 1000 / GetPreciseTicksPerSecondI());

	str += std::format(L"\nSync offset   : {:+3} ms", (m_RenderStats.syncoffset + 5000) / 10000);

#if SYNC_OFFSET_EX
	{
		const auto [so_min, so_max] = m_Syncs.MinMax();
		const auto [sod_min, sod_max] = m_SyncDevs.MinMax();
		str += std::format(L", range[{:+3.0f};{:+3.0f}], max change{:+3.0f}/{:+3.0f}",
			so_min / 10000.0f,
			so_max / 10000.0f,
			sod_min / 10000.0f,
			sod_max / 10000.0f);
	}
#endif
#if TEST_TICKS
	str += std::format(L"\n1:{:6.3f}, 2:{:6.3f}, 3:{:6.3f}, 4:{:6.3f}, 5:{:6.3f}, 6:{:6.3f} ms",
		m_RenderStats.t1 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t2 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t3 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t4 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t5 * 1000 / GetPreciseTicksPerSecond(),
		m_RenderStats.t6 * 1000 / GetPreciseTicksPerSecond());
#endif

	ID3D11RenderTargetView* pRenderTargetView = nullptr;
	HRESULT hr = m_pDevice->CreateRenderTargetView(pRenderTarget, nullptr, &pRenderTargetView);
	if (S_OK == hr) {
		SIZE rtSize = m_windowRect.Size();

		m_StatsBackground.Draw(pRenderTargetView, rtSize);

		hr = m_Font3D.Draw2DText(pRenderTargetView, rtSize, m_StatsTextPoint.x, m_StatsTextPoint.y, m_dwStatsTextColor, str.c_str());
		static int col = m_StatsRect.right;
		if (--col < m_StatsRect.left) {
			col = m_StatsRect.right;
		}
		m_Rect3D.Set({ col, m_StatsRect.bottom - 11, col + 5, m_StatsRect.bottom - 1 }, rtSize, D3DCOLOR_XRGB(128, 255, 128));
		m_Rect3D.Draw(pRenderTargetView, rtSize);


		if (CheckGraphPlacement()) {
			m_Underlay.Draw(pRenderTargetView, rtSize);

			m_Lines.Draw();

			m_SyncLine.ClearPoints(rtSize);
			m_SyncLine.AddGFPoints(m_GraphRect.left, m_Xstep, m_Yaxis, m_Yscale,
				m_Syncs.Data(), m_Syncs.OldestIndex(), m_Syncs.Size(), D3DCOLOR_XRGB(100, 200, 100));
			m_SyncLine.UpdateVertexBuffer();
			m_SyncLine.Draw();
		}
		pRenderTargetView->Release();
	}

	return hr;
}

// IMFVideoProcessor

STDMETHODIMP CDX11VideoProcessor::SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues)
{
	CheckPointer(pValues, E_POINTER);
	if (m_srcParams.cformat == CF_NONE) {
		return MF_E_TRANSFORM_TYPE_NOT_SET;
	}

	if (dwFlags & DXVA2_ProcAmp_Brightness) {
		m_DXVA2ProcAmpValues.Brightness.ll = std::clamp(pValues->Brightness.ll, m_DXVA2ProcAmpRanges[0].MinValue.ll, m_DXVA2ProcAmpRanges[0].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Contrast) {
		m_DXVA2ProcAmpValues.Contrast.ll = std::clamp(pValues->Contrast.ll, m_DXVA2ProcAmpRanges[1].MinValue.ll, m_DXVA2ProcAmpRanges[1].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Hue) {
		m_DXVA2ProcAmpValues.Hue.ll = std::clamp(pValues->Hue.ll, m_DXVA2ProcAmpRanges[2].MinValue.ll, m_DXVA2ProcAmpRanges[2].MaxValue.ll);
	}
	if (dwFlags & DXVA2_ProcAmp_Saturation) {
		m_DXVA2ProcAmpValues.Saturation.ll = std::clamp(pValues->Saturation.ll, m_DXVA2ProcAmpRanges[3].MinValue.ll, m_DXVA2ProcAmpRanges[3].MaxValue.ll);
	}

	if (dwFlags & DXVA2_ProcAmp_Mask) {
		CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

		m_D3D11VP.SetProcAmpValues(&m_DXVA2ProcAmpValues);

		if (!m_Dovi.bValid && NeedsShaderVPForFeatures() != m_bShaderVPWanted) {
			InitMediaType(&m_pFilter->m_inputMT); // switch between the D3D11 VP and the shader video processor
		}
		else if (!m_D3D11VP.IsReady()) {
			SetShaderConvertColorParams();
		}
	}

	return S_OK;
}

// IMFVideoMixerBitmap

STDMETHODIMP CDX11VideoProcessor::SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	CheckPointer(m_pDevice, E_ABORT);
	HRESULT hr = S_FALSE;

	if (pBmpParms->GetBitmapFromDC && pBmpParms->bitmap.hdc) {
		HBITMAP hBitmap = (HBITMAP)GetCurrentObject(pBmpParms->bitmap.hdc, OBJ_BITMAP);
		if (!hBitmap) {
			return E_INVALIDARG;
		}
		DIBSECTION info = {0};
		if (!::GetObjectW(hBitmap, sizeof(DIBSECTION), &info)) {
			return E_INVALIDARG;
		}
		BITMAP& bm = info.dsBm;
		if (!bm.bmWidth || !bm.bmHeight || bm.bmBitsPixel != 32 || !bm.bmBits) {
			return E_INVALIDARG;
		}

		hr = m_TexAlphaBitmap.CheckCreate(m_pDevice, DXGI_FORMAT_B8G8R8A8_UNORM, bm.bmWidth, bm.bmHeight, Tex2D_DefaultShader);
		DLogIf(FAILED(hr), L"CDX11VideoProcessor::SetAlphaBitmap() : CheckCreate() failed with error {}", HR2Str(hr));
		if (S_OK == hr) {
			m_pDeviceContext->UpdateSubresource(m_TexAlphaBitmap.pTexture, 0, nullptr, bm.bmBits, bm.bmWidthBytes, 0);
		}
	} else {
		return E_INVALIDARG;
	}

	m_bAlphaBitmapEnable = SUCCEEDED(hr) && m_TexAlphaBitmap.pShaderResource;

	if (m_bAlphaBitmapEnable) {
		m_AlphaBitmapRectSrc = { 0, 0, (LONG)m_TexAlphaBitmap.desc.Width, (LONG)m_TexAlphaBitmap.desc.Height };
		m_AlphaBitmapNRectDest = { 0, 0, 1, 1 };

		m_pAlphaBitmapVertex.Release();

		hr = UpdateAlphaBitmapParameters(&pBmpParms->params);
	}

	return hr;
}

STDMETHODIMP CDX11VideoProcessor::UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms)
{
	CheckPointer(pBmpParms, E_POINTER);
	CAutoLock cRendererLock(&m_pFilter->m_RendererLock);

	CheckPointer(m_pDevice, E_ABORT);
	if (m_bAlphaBitmapEnable) {
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_SrcRect) {
			m_AlphaBitmapRectSrc = pBmpParms->rcSrc;
			m_pAlphaBitmapVertex.Release();
		}
		if (!m_pAlphaBitmapVertex) {
			HRESULT hr = CreateVertexBuffer(m_pDevice, &m_pAlphaBitmapVertex, m_TexAlphaBitmap.desc.Width, m_TexAlphaBitmap.desc.Height, m_AlphaBitmapRectSrc, 0, false);
			if (FAILED(hr)) {
				m_bAlphaBitmapEnable = false;
				return hr;
			}
		}
		if (pBmpParms->dwFlags & MFVideoAlphaBitmap_DestRect) {
			m_AlphaBitmapNRectDest = pBmpParms->nrcDest;
		}
		DWORD validFlags = MFVideoAlphaBitmap_SrcRect|MFVideoAlphaBitmap_DestRect;

		return ((pBmpParms->dwFlags & validFlags) == validFlags) ? S_OK : S_FALSE;
	} else {
		return MF_E_NOT_INITIALIZED;
	}
}

void CDX11VideoProcessor::SetCallbackDevice()
{
	if (!m_bCallbackDeviceIsSet && m_pDevice && m_pFilter->m_pSub11CallBack) {
		m_bCallbackDeviceIsSet = SUCCEEDED(m_pFilter->m_pSub11CallBack->SetDevice11(m_pDevice));
	}
}

void CDX11VideoProcessor::UpdateSubPic()
{
	ASSERT(m_pDevice);

	if (m_pFilter->m_pSubPicProvider) {
		if (m_pSubPicAllocator) {
			m_pSubPicAllocator->ChangeDevice(m_pDevice);
		}

		if (m_pFilter->m_pSubPicQueue) {
			m_pFilter->m_pSubPicQueue->Invalidate();
			m_pFilter->m_pSubPicQueue->SetSubPicProvider(m_pFilter->m_pSubPicProvider);
		}
	}
}

void CDX11VideoProcessor::SwitchFullScreen(bool set)
{
	m_bFullScreen = set;

	if (HandleHDRToggle()) {
		InitMediaType(&m_pFilter->m_inputMT);
		InitSwapChain(false);
	}
}

void CDX11VideoProcessor::SetPGSSubtitles(bool bPGSSubtitles) {
	if (bPGSSubtitles != m_bPGSSubtitles) {
		m_bPGSSubtitles = bPGSSubtitles;

		CAutoLock cRendererLock(&m_pFilter->m_RendererLock);
		UpdateBitmapShader();
	}
}
