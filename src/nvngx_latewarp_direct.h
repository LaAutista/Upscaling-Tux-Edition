#pragma once

// Direct NGX call of NVIDIA Reflex 2 Frame Warp ("Latewarp", NGX feature 15, nvngx_latewarp.dll).
//
// Same arrangement as nvngx_dlss_sr_direct: Streamline has initialized the driver NGX core for the plugin's D3D12
// device; this binds the core's exported feature operations and owns its own parameter map and feature handle.
// The runtime file is NVIDIA's and is not part of this mod: the user copies nvngx_latewarp.dll from a game that
// ships it into Data\F4SE\Plugins\Upscaling\Streamline. Without it CreateFeature fails and the caller falls back.
//
// Parameter contract: chasmlol/reflex2-warp-lab docs/FINDINGS.md (MIT), checked on Proton with its self-test.
// The runtime keeps no history: one evaluate warps the colour and depth passed in that call.

#include <d3d12.h>
#include <nvsdk_ngx.h>

#include <cstdint>
#include <vector>

namespace nvngx::latewarp
{
	struct D3D12Parameters
	{
		ID3D12Resource* hudlessColor = nullptr;  // COMMON; the picture to warp, output size
		ID3D12Resource* depth = nullptr;         // COMMON; device depth in the red channel, top-left depthWidth x depthHeight
		ID3D12Resource* noWarpMask = nullptr;    // optional, COMMON; red > 0 = this pixel stays where it is, output size
		ID3D12Resource* output = nullptr;        // COMMON; needs ALLOW_UNORDERED_ACCESS, output size
		ID3D12Resource* matrixBuffer = nullptr;  // 128 bytes: M (target clip -> rendered clip) and inverse(M), read by the GPU
		std::uint32_t width = 0, height = 0;
		std::uint32_t depthWidth = 0, depthHeight = 0;
		bool depthInverted = false;
	};

	class D3D12Backend
	{
	public:
		D3D12Backend() = default;
		D3D12Backend(const D3D12Backend&) = delete;
		D3D12Backend& operator=(const D3D12Backend&) = delete;

		// True once it is known that this session cannot use the runtime (no core, file missing, unsupported).
		bool IsUnavailable() const { return unavailable_; }

		// Records one warp into the list. NGX replaces the descriptor heaps on the list: re-bind afterwards.
		bool Evaluate(ID3D12GraphicsCommandList* a_commandList, const D3D12Parameters& a_parameters);

		// Immediate release of every handle. Caller has drained the GPU queue.
		void ReleaseAll();

	private:
		using PFun_AllocateParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
		using PFun_DestroyParameters = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
		using PFun_CreateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
		using PFun_EvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
		using PFun_ReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);

		bool Bind();
		void MarkUnavailable(const char* a_reason, NVSDK_NGX_Result a_result);

		bool bindAttempted_ = false;
		bool unavailable_ = false;
		int evaluateFailures_ = 0;
		PFun_AllocateParameters allocateParameters_ = nullptr;
		PFun_DestroyParameters destroyParameters_ = nullptr;
		PFun_CreateFeature createFeature_ = nullptr;
		PFun_EvaluateFeature evaluateFeature_ = nullptr;
		PFun_ReleaseFeature releaseFeature_ = nullptr;

		NVSDK_NGX_Parameter* parameters_ = nullptr;
		NVSDK_NGX_Handle* feature_ = nullptr;
		// A feature replaced after a size change may still be referenced by lists in flight: kept until ReleaseAll.
		std::vector<NVSDK_NGX_Handle*> retired_;
		std::uint32_t width_ = 0, height_ = 0, frameId_ = 0;
	};
}
