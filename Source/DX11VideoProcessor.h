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

#pragma once

#include <DXGI1_2.h>
#include <dxva2api.h>
#include <dxgi1_5.h>
#include <strmif.h>
#include <map>
#include "IVideoRenderer.h"
#include "DX11Helper.h"
#include "D3D11VP.h"
#include "D3DUtil/D3D11Font.h"
#include "D3DUtil/D3D11Geometry.h"
#include "VideoProcessor.h"
#include "SubPic/DX11SubPic.h"
#include "FadeDetector.h"
#include "ActiveAreaDetector.h"
#include "EwaJincLut.h"
#include "AutoProfile.h"
#include "Lut3DLoader.h"
#include "DisplayLut.h"

#include <atomic>
#include <vector>

#define TEST_SHADER 0

class CVideoRendererInputPin;

class CDX11VideoProcessor
	: public CVideoProcessor
{
private:
	friend class CVideoRendererInputPin;

	// Direct3D 11
	CComPtr<ID3D11Device1>        m_pDevice;
	CComPtr<ID3D11DeviceContext1> m_pDeviceContext;
	CComPtr<ID3D11SamplerState>   m_pSamplerPoint;
	CComPtr<ID3D11SamplerState>   m_pSamplerLinear;
	CComPtr<ID3D11SamplerState>   m_pSamplerLinearClamp;
	CComPtr<ID3D11SamplerState>   m_pSamplerDither;
	CComPtr<ID3D11BlendState>     m_pAlphaBlendState;
	CComPtr<ID3D11VertexShader>   m_pVS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_Simple;
	CComPtr<ID3D11PixelShader>    m_pPS_BitmapToFrame;
	CComPtr<ID3D11InputLayout>    m_pVSimpleInputLayout;
	CComPtr<ID3D11Buffer>         m_pVertexBuffer;
	CComPtr<ID3D11Buffer>         m_pResizeShaderConstantBuffer;
	CComPtr<ID3D11Buffer>         m_pHalfOUtoInterlaceConstantBuffer;
	// must match cbuffer PS_CONSTANTS in ps_interpolation_*.hlsl / ps_convolution.hlsl (16-byte packed)
	struct PS_RESIZE_CONSTANTS {
		float wh[2];
		float dxdy[2];
		float scale[2];
		float arStrength;
		float scaleSpace; // 0 = gamma/as-is, 1 = linear-light (downscale), 2 = sigmoidal (upscale)
	};
	static_assert(sizeof(PS_RESIZE_CONSTANTS) % 16 == 0);

	// must match cbuffer PS_CONSTANTS in ps_final_pass.hlsl (16-byte packed)
	struct PS_FINAL_PASS_CONSTANTS {
		float ditherCoordScale[2];
		float ditherOffset[2];
		float lutParams[4];    // x = (N-1)/N, y = 0.5/N, z = enabled, w = reserved
		float effectParams[4]; // x = grainStrength, y = frameSeed (exact integer <= 2^23), z = casSharpness, w = reserved
		float texParams[4];    // xy = 1/texSize, z = ditherEnabled, w = reserved
		float casClamp[4];     // xy = minUV, zw = maxUV
	};
	static_assert(sizeof(PS_FINAL_PASS_CONSTANTS) % 16 == 0);

	CComPtr<ID3D11Buffer>             m_pFinalPassConstantBuffer;
	CComPtr<ID3D11Texture3D>          m_pLut3D;
	CComPtr<ID3D11ShaderResourceView> m_pLut3DSRV;
	UINT                              m_uLut3DSize = 0;
	std::wstring                      m_sLoadedLut3DPath;
	CComPtr<ID3D11Texture2D>      m_pEwaJinc3Lut;
	CComPtr<ID3D11ShaderResourceView> m_pEwaJinc3LutSRV;
	CComPtr<ID3D11Texture2D>      m_pEwaJinc3SharpLut;
	CComPtr<ID3D11ShaderResourceView> m_pEwaJinc3SharpLutSRV;
	static constexpr UINT MAX_UPSCALE_LUTS = 4;
	CComPtr<ID3D11Texture2D>          m_pRavuZoomLuts[MAX_UPSCALE_LUTS];
	CComPtr<ID3D11ShaderResourceView> m_pRavuZoomLutSRVs[MAX_UPSCALE_LUTS];
	bool                              m_bRavuZoomLutNearest[MAX_UPSCALE_LUTS] = {};
	UINT                              m_uRavuZoomLutCount = 0;
	ID3D11ShaderResourceView*         m_pActiveUpscaleLutSRVs[MAX_UPSCALE_LUTS] = {};
	bool                              m_bActiveUpscaleLutNearest[MAX_UPSCALE_LUTS] = {};
	UINT                              m_uActiveUpscaleLutCount = 0;

	DXGI_SWAP_EFFECT              m_UsedSwapEffect = DXGI_SWAP_EFFECT_DISCARD;

#if TEST_SHADER
	CComPtr<ID3D11PixelShader>    m_pPS_TEST;
#endif

	Tex11Video_t m_TexSrcVideo; // for copy of frame
	Tex2D_t m_TexConvertOutput;
	Tex2D_t m_TexResize;        // for intermediate result of two-pass resize
	Tex2D_t m_TexDeband;        // result of the debanding pass

	// auto profile: LUT for the display, used when no user LUT is loaded
	CComPtr<ID3D11Texture3D>          m_pDisplayLut;
	CComPtr<ID3D11ShaderResourceView> m_pDisplayLutSRV;
	std::wstring   m_sDisplayIccPath;
	std::wstring   m_sDisplayLutKey;
	const wchar_t* m_strDisplayLut = nullptr;
	void UpdateDisplayLut();

	// A/B split: the left part is rendered a second time without the enhancements
	Tex2D_t m_TexAbOriginal;
	bool m_bAbBypass = false;
	bool m_bSkipDisplayLut = false; // screenshots keep the video colors
	void RenderAbOriginal(ID3D11Texture2D* pBackBuffer);
	Tex2D_t m_TexFadeSmall;     // small copy of the frame for the fade detection
	CComPtr<ID3D11Texture2D> m_pFadeStaging[3]; // CPU readable copies, read two frames later to avoid stalling the GPU
	std::vector<float> m_FadeLuma; // luma of the copy that was read back
	UINT m_FadeFrame      = 0;
	int  m_FadeMapFails   = 0;
	UINT m_SampleCounter  = 0;          // counts the decoded frames that were received
	UINT m_FadeSampleId   = UINT_MAX;   // the frame the fade detection has seen last: a redraw of it is not a new frame
	CFadeDetector m_FadeDetector;
	CActiveAreaDetector m_ActiveAreaDetector;

	// GPU time of the fade detection and debanding passes, measured only while the statistics are shown
	CComPtr<ID3D11Query> m_pQDisjoint[4];
	CComPtr<ID3D11Query> m_pQStart[4];
	CComPtr<ID3D11Query> m_pQEnd[4];
	UINT  m_QueryWrite    = 0;
	UINT  m_QueryRead     = 0;
	UINT  m_QueryPending  = 0;
	bool  m_bDebandTimerOpen = false;
	bool  m_DebandTimed   = false;
	float m_DebandGpuMs   = 0.0f;
	CTex2DRing m_TexsPostScale;
	Tex2D_t m_TexDither;

	// for GetAlignmentSize()
	struct Alignment_t {
		Tex11Video_t texture;
		ColorFormat_t cformat = {};
		LONG cx = {};
	} m_Alignment;

	// D3D11 Video Processor
	CD3D11VP m_D3D11VP;

	CComPtr<ID3D11Buffer> m_pCorrectionConstants;
	CComPtr<ID3D11PixelShader> m_pPSCorrection;
	CComPtr<ID3D11PixelShader> m_pPSDeband;
	CComPtr<ID3D11Buffer>      m_pDebandConstants;
	CComPtr<ID3D11PixelShader> m_pPSFadeDown;
	CComPtr<ID3D11Buffer>      m_pFadeConstants;

	// per-frame measurement of the content peak, for the HDR to SDR conversion and local tone mapping
	CComPtr<ID3D11ComputeShader>        m_pCSHdrHist;
	CComPtr<ID3D11ComputeShader>        m_pCSHdrResolve;
	CComPtr<ID3D11Buffer>               m_pHdrHistBuffer;
	CComPtr<ID3D11UnorderedAccessView>  m_pHdrHistUAV;
	CComPtr<ID3D11Buffer>               m_pHdrStateBuffer;
	CComPtr<ID3D11UnorderedAccessView>  m_pHdrStateUAV;
	CComPtr<ID3D11ShaderResourceView>   m_pHdrStateSRV;
	CComPtr<ID3D11Buffer>               m_pHdrMeasureConstants;
	CComPtr<ID3D11Buffer>               m_pHdrResolveConstants;
	CComPtr<ID3D11Buffer>               m_pHdrStateStaging; // for the statistics only
	bool  m_bSdrMeasureActive     = false; // the measuring variant of the correction shader is in use
	bool  m_bHdrLocalMeasureActive = false; // the measuring variant of the local tone mapping shader is in use
	bool  m_bHdrStatsCopyPending  = false;
	float m_fHdrMeasuredPeakNits  = 0.0f;
	float m_fHdrSmoothedPeakNits  = 0.0f;
	float m_fLastSdrPeak          = -1.0f;
	bool  m_bHdrMeasuredValid     = false;
	UINT  m_HdrMeasureSampleId    = UINT_MAX;
	bool  m_bHdrMeasuredSecond    = false;

	struct HdrMeasureConstants_t {
		UINT rectOrigin[2];
		UINT rectSize[2];
	};
	struct HdrResolveConstants_t { // must match cbuffer ResolveConstants in cs_hdr_resolve.hlsl
		float frameTime;
		float releaseTime;
		float sceneCutPQ;
		float peakFraction;
		float windowTime;
		float peakFloor;
		float padding[2];
	};
	const wchar_t* m_strCorrection = nullptr;

	// HDR tonemapping
	struct HDRParamsConstantBuffer_t {
		float MasteringMinLuminanceNits;
		float MasteringMaxLuminanceNits;
		float maxCLL;
		float maxFALL;
		float displayMaxNits;
		UINT selection; // 1 = ACES, 2 = Reinhard, 3 = Habel, 4 = Möbius, 5 = BT2390, 6 = ST 2094-10
		float padding[2];
	};
	struct DoViDynamicConstantsBuffer_t {
		float trim_chroma_weight;
		float trim_saturation_gain;
		float trim_slope;
		float trim_offset;
		float trim_power;
		UINT enabled;
		float padding[2];
	};
	HDRParamsConstantBuffer_t m_lastHDRParamsConstantBuffer = {};
	DoViDynamicConstantsBuffer_t m_lastDoViDynamicConstantsBuffer = {};
	CComPtr<ID3D11Buffer> m_pHDR10ToneMappingConstants;
	CComPtr<ID3D11Buffer> m_pDoViDynamicConstants;
	CComPtr<ID3D11PixelShader> m_pPSHDR10ToneMapping;

	// D3D11 Shader Video Processor
	CComPtr<ID3D11PixelShader> m_pPSConvertColor;
	CComPtr<ID3D11PixelShader> m_pPSConvertColorDeint;
	struct {
		bool bEnable = false;
		ID3D11Buffer* pVertexBuffer = nullptr;
		ID3D11Buffer* pConstants = nullptr;
		void Release() {
			bEnable = false;
			SAFE_RELEASE(pVertexBuffer);
			SAFE_RELEASE(pConstants);
		}
	} m_PSConvColorData;

	CComPtr<ID3D11Buffer> m_pDoviCurvesConstantBuffer;

	CComPtr<ID3D11PixelShader> m_pShaderUpscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderUpscaleY;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleX;
	CComPtr<ID3D11PixelShader> m_pShaderDownscaleY;

	std::vector<ExternalPixelShader11_t> m_pPreScaleShaders;
	std::vector<ExternalPixelShader11_t> m_pPostScaleShaders;
	CComPtr<ID3D11Buffer> m_pPostScaleConstants;
	CComPtr<ID3D11PixelShader> m_pPSHalfOUtoInterlace;
	CComPtr<ID3D11PixelShader> m_pPSFinalPass;

	CComPtr<IDXGIFactory2>   m_pDXGIFactory2;
	CComPtr<IDXGISwapChain1> m_pDXGISwapChain1;
	CComPtr<IDXGISwapChain4> m_pDXGISwapChain4;
	CComPtr<IDXGIOutput>    m_pDXGIOutput;
	DXGI_COLOR_SPACE_TYPE m_currentSwapChainColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

	// Input parameters
	DXGI_FORMAT m_srcDXGIFormat = DXGI_FORMAT_UNKNOWN;

	// D3D11 VP texture format
	DXGI_FORMAT m_D3D11OutputFmt = DXGI_FORMAT_UNKNOWN;

	// intermediate texture format
	DXGI_FORMAT m_InternalTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;

	// swap chain format
	DXGI_FORMAT m_SwapChainFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
	UINT32 m_DisplayBitsPerChannel = 8;

	D3D11_VIDEO_FRAME_FORMAT m_SampleFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;

	CComPtr<IDXGIFactory1> m_pDXGIFactory1;

	bool m_bSubPicWasRendered = false;

	// AlphaBitmap
	Tex2D_t m_TexAlphaBitmap;
	CComPtr<ID3D11Buffer> m_pAlphaBitmapVertex;

	// Statistics
	CD3D11Rectangle m_StatsBackground;
	CD3D11Font      m_Font3D;
	CD3D11Rectangle m_Rect3D;
	CD3D11Rectangle m_Underlay;
	CD3D11Lines     m_Lines;
	CD3D11Polyline  m_SyncLine;

	bool m_bExclusiveScreen = false;
	bool m_bFullScreen = false;

	int m_iVPSuperRes = SUPERRES_Disable;
	bool m_bVPUseSuperRes = false; // but it is not exactly
	int m_iAppliedSuperRes = -1;
	UINT m_PowerCheckSample = 0;

	bool m_bVPRTXVideoHDR = false;
	bool m_bVPUseRTXVideoHDR = false;

	bool m_bHdrPassthroughSupport             = false;
	std::atomic_bool m_bHdrDisplaySwitching   = false; // switching HDR display in progress
	bool m_bHdrDisplayModeEnabled             = false;
	bool m_bHdrAllowSwitchDisplay             = true;
	bool m_bACMEnabled                        = false;

	UINT m_srcVideoTransferFunction = 0; // need a description or rename

	std::map<std::wstring, bool> m_hdrModeSavedState;
	std::map<std::wstring, bool, std::less<>> m_hdrModeStartState;

	struct HDRMetadata {
		DXGI_HDR_METADATA_HDR10 hdr10 = {};
		bool bValid = false;
	};
	HDRMetadata m_hdr10 = {};
	HDRMetadata m_lastHdr10 = {};

	UINT m_DoviMaxMasteringLuminance = 0;
	UINT m_DoviMinMasteringLuminance = 0;
	UINT m_DoviMaxContentLightLevel = 0;
	UINT m_DoviMaxFrameAverageLightLevel = 0;

	struct DoviExtensionMetadata_t {
		struct L1_t {
			uint16_t min_pq = 0;
			uint16_t max_pq = 0;
			uint16_t avg_pq = 0;
			bool present = false;

			bool operator==(const L1_t& other) const {
				return min_pq == other.min_pq && max_pq == other.max_pq && avg_pq == other.avg_pq;
			}
			bool operator!=(const L1_t& other) const {
				return !(*this == other);
			}
		};
		L1_t L1;
		L1_t L1Cached;

		struct L2_t {
			float trim_slope = 0.f;
			float trim_offset = 0.f;
			float trim_power = 0.f;
			float trim_saturation_gain = 0.f;
			float trim_chroma_weight = 0.f;
			bool present = false;
		};
		L2_t L2;

		struct L5_t {
			uint16_t left_offset = 0;
			uint16_t right_offset = 0;
			uint16_t top_offset = 0;
			uint16_t bottom_offset = 0;
			bool present = false;
		};
		L5_t L5;
	} m_DoviExtensionMetadata;

	HMONITOR m_lastFullscreenHMonitor = nullptr;
	AutoProfile::DisplayProfile_t m_DisplayProfile;
	AutoProfile::ResolvedPipeline_t m_ResolvedProfile;
	AutoProfile::CGpuFrameGovernor m_GpuGovernor;

	D3DCOLOR m_dwStatsTextColor = D3DCOLOR_XRGB(255, 255, 255);

	// SubPic
	CComPtr<CDX11SubPicAllocator> m_pSubPicAllocator;
	bool m_bCallbackDeviceIsSet = false;
	void SetCallbackDevice();
	void UpdateSubPic();

	std::atomic_bool m_bDisplayModeChangeAfterHDRToggle = false;
	CCritSec m_HDRToggleLock;

	bool m_bHDRModeChangeOutside = false;

	void QueryDisplayOutputDesc1(const bool bHdrOutput, const bool updateMaxDisplayLum);
	void FillDisplayParams();

public:
	CDX11VideoProcessor(CMpcVideoRenderer* pFilter, const Settings_t& config, HRESULT& hr);
	~CDX11VideoProcessor() override;

	int Type() override { return VP_DX11; }

	HRESULT Init(const HWND hwnd, const bool displayHdrChanged, bool* pChangeDevice = nullptr) override;
	bool Initialized() const;

private:
	void ReleaseVP();
	void ReleaseDevice();
	void ReleaseSwapChain();

	UINT GetPostScaleSteps();

	HRESULT CreatePShaderFromResource(ID3D11PixelShader** ppPixelShader, UINT resid);
	void SetShaderConvertColorParams();
	float GetSdrToneMappingPeak() const;
	bool HdrMeasureSupported() const;
	HRESULT InitHdrMeasure();
	void ReleaseHdrMeasure();
	void ResetHdrMeasureState();
	HRESULT MeasureHdrPeak(const Tex2D_t& tex, const CRect& rect, const bool second = false);
	// geometry of the texture given to MeasureHdrPeak(): where the whole picture is and how it was turned
	CRect m_measurePicture;
	int   m_measureRotation = 0;
	bool  m_measureFlip = false;
	void CropMeasureRect(CRect& r, const PictureArea_t& area) const;
	void ReadHdrMeasureStats();
	void SetShaderLuminanceParams();

	int HdrLocalToneMappingType() const;
	HRESULT CreateHDR10ToneMappingShader();
	void SetHDR10ShaderParams(float, float, float, float, float, int);
	void SetDolbyVisionDynamicParams();

	HRESULT SetShaderDoviCurvesPoly();
	HRESULT SetShaderDoviCurves();

	void UpdateTexParams(int cdepth);
	void UpdateRenderRect();
	void UpdateScalingStrings();

	void CalcStatsParams() override;

	HRESULT MemCopyToTexSrcVideo(const BYTE* srcData, const int srcPitch);

	bool Preferred10BitOutput() const {
		return m_DisplayBitsPerChannel >= 10 && (m_InternalTexFmt == DXGI_FORMAT_R10G10B10A2_UNORM || m_InternalTexFmt == DXGI_FORMAT_R16G16B16A16_FLOAT);
	}
	bool IsHdrPassthroughActive() const {
		return m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping);
	}
	bool IsHdrEncodedOutput() const {
		const bool passthrough = IsHdrPassthroughActive();
		const bool sdrOut = m_bConvertToSdr && !passthrough;
		const auto tf = m_srcExFmt.VideoTransferFunction;
		return !sdrOut && (tf == MFVideoTransFunc_2084
			|| m_Dovi.bValid
			|| (tf == MFVideoTransFunc_HLG && (passthrough || m_srcExFmt.VideoPrimaries != MFVideoPrimaries_BT2020)));
	}
	bool ShouldUseVPSuperRes() const {
		if (!m_bVPScaling || m_iVPSuperRes == SUPERRES_Disable || !m_D3D11VP.IsVideoDeviceOk()) {
			return false;
		}
		if (m_VendorId != PCIV_NVIDIA && m_VendorId != PCIV_INTEL) {
			return false;
		}
		if (m_ResolvedProfile.scaleMode != AutoProfile::AutoScaleMode::Upscale) {
			return false;
		}
		if (m_bACMEnabled && !m_bVPUseRTXVideoHDR && m_iProfileBitDepth > 8) {
			return false;
		}
		const UINT srcW = m_srcRectWidth ? m_srcRectWidth : m_srcWidth;
		const UINT srcH = m_srcRectHeight ? m_srcRectHeight : m_srcHeight;
		if (!srcW || !srcH) {
			return false;
		}
		const UINT maxSide = std::max(srcW, srcH);
		const UINT minSide = std::min(srcW, srcH);
		switch (m_iVPSuperRes) {
		case SUPERRES_SD:    return maxSide <= 1024u && minSide <= 576u;
		case SUPERRES_720p:  return maxSide <= 1280u && minSide <= 720u;
		case SUPERRES_1080p: return maxSide <= 2048u && minSide <= 1088u;
		case SUPERRES_1440p: return maxSide <= 2560u && minSide <= 1440u;
		default:             return false;
		}
	}
	bool EffectiveVPScaling() const {
		if (!m_bVPScaling) {
			return false;
		}
		if (m_bAutoProfile && !m_ResolvedProfile.useD3D11VP && !m_bVPUseRTXVideoHDR
				&& !m_ResolvedProfile.powerSaving
				&& !ShouldUseVPSuperRes()
				&& m_ResolvedProfile.scaleMode != AutoProfile::AutoScaleMode::Bypass) {
			return false; // let shader scaler run so auto linear/sigmoidal/anti-ringing apply
		}
		return true;
	}
	int m_iProfileBitDepth = 8; // bit depth of the media being initialized, for UpdateAutoProfile()

	bool NeedsShaderVPForFeatures() const {
		if ((m_bAutoProfile && m_ResolvedProfile.useD3D11VP) || IsHdrEncodedOutput()) {
			return false;
		}
		const bool passthrough = m_bHdrPassthroughSupport && (m_bHdrPassthrough || m_bHdrLocalToneMapping);
		// RTX Video HDR exists only on Nvidia D3D11 VP, keep it and let the driver apply the saturation
		const bool rtxVideoHdr = m_bVPRTXVideoHDR && passthrough && m_VendorId == PCIV_NVIDIA && m_iTexFormat != TEXFMT_8INT && !SourceIsHDR();
		// at default saturation the linear and Oklab modes change nothing
		const bool saturation = EffectiveSaturationMode() >= SATMODE_LinearLight && !rtxVideoHdr
			&& std::abs(DXVA2FixedToFloat(m_DXVA2ProcAmpValues.Saturation) - 1.0f) > 1e-4f;
		// same conditions as IsDebandActive() (IsHdrEncodedOutput() is already false here)
		const bool deband = (m_iDebandStrength > DEBAND_Off || m_iDebandFadeStrength > 0) && !rtxVideoHdr;
		return saturation || deband;
	}
	bool NeedsHighPrecisionInternalTex() const {
		if (m_bAutoProfile) {
			const bool needsDisplayLut = IsLut3DAllowed()
				&& (m_ResolvedProfile.useIccLut
					|| m_ResolvedProfile.colorMgmt == AutoProfile::ColorMgmtMode::WideGamutOklab
					|| m_ResolvedProfile.targetGamma == AutoProfile::TargetGamma::Bt1886);
			const bool useShaderScale = !EffectiveVPScaling();
			const bool scaleHighPrec = useShaderScale
				&& (m_ResolvedProfile.useHighPrecision || m_bLinearDownscale || m_bSigmoidalUpscale);
			return scaleHighPrec || needsDisplayLut || NeedsShaderVPForFeatures()
				|| (m_bConvertToSdr && !IsHdrPassthroughActive() && SourceIsHDR10orHLG());
		}
		return NeedsShaderVPForFeatures()
			|| m_bLinearDownscale || m_bSigmoidalUpscale
			|| (m_bConvertToSdr && !IsHdrPassthroughActive() && SourceIsHDR10orHLG());
	}
	bool EffectiveAntiRinging() const {
		return !m_bAbBypass && (m_bAntiRinging || (m_bAutoProfile && m_ResolvedProfile.useAntiRinging));
	}
	bool EffectiveLinearDownscale() const {
		return m_bLinearDownscale || (m_bAutoProfile && m_ResolvedProfile.useLinearDownscale);
	}
	bool EffectiveSigmoidalUpscale() const {
		return m_bSigmoidalUpscale || (m_bAutoProfile && m_ResolvedProfile.useSigmoidalUp);
	}
	int EffectiveSaturationMode() const {
		if (m_iSaturationMode != SATMODE_Legacy) {
			return m_iSaturationMode;
		}
		return (m_bAutoProfile && m_ResolvedProfile.useOklabGamut) ? SATMODE_Oklab : SATMODE_Legacy;
	}
	int EffectiveHdrMaxNits() const {
		if (m_bAutoProfile && m_DisplayProfile.hdrEnabled && m_iHdrDisplayMaxNits == HDR_NITS_DEF) {
			return static_cast<int>(m_ResolvedProfile.effectiveMaxNits);
		}
		return m_iHdrDisplayMaxNits;
	}
	bool IsLut3DAllowed() const {
		return !m_bHdrDisplayModeEnabled && !m_bACMEnabled;
	}
	// sharpen and grain are made for SDR values, not for PQ/HLG output
	bool AllowSdrPostFx() const {
		return !IsHdrEncodedOutput() && !m_bVPUseRTXVideoHDR;
	}
	bool HasFinalPassEffects() const {
		return (m_pLut3DSRV && IsLut3DAllowed())
			|| (m_pDisplayLutSRV && IsLut3DAllowed())
			|| (AllowSdrPostFx() && (m_fFilmGrainStrength > 0.0f || m_fCasSharpness > 0.0f));
	}
	float GetScaleSpace(bool isDownscale) const {
		// When m_pPSCorrection is active (D3D11VP path), ResizeShaderPass runs before PQ/HLG->SDR or BT.2020 fix.
		if (m_bAbBypass || IsHdrEncodedOutput() || m_pPSCorrection != nullptr || m_InternalTexFmt != DXGI_FORMAT_R16G16B16A16_FLOAT) {
			return 0.0f;
		}
		if (isDownscale && EffectiveLinearDownscale()) {
			return 1.0f;
		}
		if (!isDownscale && EffectiveSigmoidalUpscale()) {
			return 2.0f;
		}
		return 0.0f;
	}

	bool HandleHDRToggle();
	bool ToggleHDR(const DisplayConfig_t& displayConfig, const bool bEnableAdvancedColor);

public:
	HRESULT SetDevice(ID3D11Device *pDevice, ID3D11DeviceContext *pContext);
	HRESULT InitSwapChain(bool bWindowChanged);

	BOOL VerifyMediaType(const CMediaType* pmt) override;
	BOOL InitMediaType(const CMediaType* pmt) override;

	HRESULT InitializeD3D11VP(const FmtConvParams_t& params, const UINT width, const UINT height, const CMediaType* pmt);
	HRESULT InitializeTexVP(const FmtConvParams_t& params, const UINT width, const UINT height);
	void UpdatFrameProperties(); // use this after receiving modified frame from hardware decoder

	BOOL GetAlignmentSize(const CMediaType& mt, SIZE& Size) override;

	HRESULT ProcessSample(IMediaSample* pSample) override;
	HRESULT CopySample(IMediaSample* pSample);
	// Render: 1 - render first fied or progressive frame, 2 - render second fied, 0 or other - forced repeat of render.
	HRESULT Render(int field, const REFERENCE_TIME frameStartTime) override;
	HRESULT FillBlack() override;

	void SetVideoRect(const CRect& videoRect)      override;
	HRESULT SetWindowRect(const CRect& windowRect) override;
	HRESULT Reset(bool bDisplayModeChange) override;
	bool IsInit() const override { return m_bHdrDisplaySwitching; }

	HRESULT GetCurentImage(long *pDIBImage) override;
	HRESULT GetDisplayedImage(BYTE **ppDib, unsigned* pSize) override;
	HRESULT GetVPInfo(std::wstring& str) override;

	// Settings
	void Configure(const Settings_t& config) override;

	void SetRotation(int value) override;
	void SetStereo3dTransform(int value) override;

	void Flush() override;
	void ResetMetadata(bool resetDovi = true) override;

	void ClearPreScaleShaders() override;
	void ClearPostScaleShaders() override;

	HRESULT AddPreScaleShader(const std::wstring& name, const std::string& srcCode) override;
	HRESULT AddPostScaleShader(const std::wstring& name, const std::string& srcCode) override;

	ISubPicAllocator* GetSubPicAllocator() override;

	void SwitchFullScreen(bool set) override;

	void SetPGSSubtitles(bool bPGSSubtitles) override;

private:
	void UpdateTexures();
	void UpdatePostScaleTexures();
	void UpdateUpscalingShaders();
	void UpdateDownscalingShaders();
	HRESULT UpdateConvertColorShader();
	HRESULT EnsureEwaJinc3Luts();
	void ReleaseEwaJinc3Luts();
	HRESULT EnsureRavuZoomLut();
	void ReleaseRavuZoomLut();
	HRESULT LoadLut3DFile(const std::wstring& path);
	void ReleaseLut3D();
	void UpdateAutoProfile();
	void SyncSuperRes();
	void UpdateBitmapShader();

	HRESULT D3D11VPPass(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second);
	HRESULT ConvertColorPass(ID3D11Texture2D* pRenderTarget);
	bool IsDebandActive() const;
	HRESULT DebandPass(Tex2D_t*& pInputTexture, const CRect& srcRect, const int strength);
	void ResetFadeDetection();
	void UpdateFadeDetection(Tex2D_t* pInputTexture, const CRect& srcRect, const double rateScale);
	void StartDebandTimer();
	void StopDebandTimer();
	void CollectDebandTimer();
	void ReleaseDebandTimer();
	HRESULT ResizeShaderPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const int rotation);
	HRESULT FinalPass(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect);

	void DrawSubtitles(ID3D11Texture2D* pRenderTarget);
	HRESULT Process(ID3D11Texture2D* pRenderTarget, const CRect& srcRect, const CRect& dstRect, const bool second);

	HRESULT AlphaBlt(ID3D11ShaderResourceView* pShaderResource, ID3D11Texture2D* pRenderTarget,
					 ID3D11Buffer* pVertexBuffer, D3D11_VIEWPORT* pViewPort,
					 ID3D11SamplerState* pSampler);
	HRESULT TextureCopyRect(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
							const CRect& srcRect, const CRect& destRect,
							ID3D11PixelShader* pPixelShader, ID3D11Buffer* pConstantBuffer,
							const int iRotation, const bool bFlip);

	HRESULT TextureResizeShader(const Tex2D_t& Tex, ID3D11Texture2D* pRenderTarget,
								const CRect& srcRect, const CRect& destRect,
								ID3D11PixelShader* pPixelShader,
								const int iRotation, const bool bFlip, const bool isDownscale);

	void UpdateStatsPresent();
	void UpdateStatsStatic() override;
	//void UpdateStatsPostProc();
	HRESULT DrawStats(ID3D11Texture2D* pRenderTarget);

public:
	// IMFVideoProcessor
	STDMETHODIMP SetProcAmpValues(DWORD dwFlags, DXVA2_ProcAmpValues *pValues) override;

	// IMFVideoMixerBitmap
	STDMETHODIMP SetAlphaBitmap(const MFVideoAlphaBitmap *pBmpParms) override;
	STDMETHODIMP UpdateAlphaBitmapParameters(const MFVideoAlphaBitmapParams *pBmpParms) override;
};
