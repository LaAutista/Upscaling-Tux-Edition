#include "nvngx_latewarp_direct.h"

#include <type_traits>

namespace nvngx::latewarp
{
	namespace
	{
		constexpr NVSDK_NGX_Feature kFeature = NVSDK_NGX_Feature_Reserved15;

		void SetSubrect(NVSDK_NGX_Parameter* a_parameters, const char* a_key, std::uint32_t a_width, std::uint32_t a_height)
		{
			char name[96];
			snprintf(name, sizeof(name), "%s.Subrect.Base.X", a_key);
			a_parameters->Set(name, 0u);
			snprintf(name, sizeof(name), "%s.Subrect.Base.Y", a_key);
			a_parameters->Set(name, 0u);
			snprintf(name, sizeof(name), "%s.Subrect.Width", a_key);
			a_parameters->Set(name, a_width);
			snprintf(name, sizeof(name), "%s.Subrect.Height", a_key);
			a_parameters->Set(name, a_height);
		}
	}

	void D3D12Backend::MarkUnavailable(const char* a_reason, NVSDK_NGX_Result a_result)
	{
		if (!unavailable_) {
			logger::warn("[FrameWarp] NVIDIA runtime not used this session: {} (result=0x{:08X})", a_reason, static_cast<std::uint32_t>(a_result));
		}
		unavailable_ = true;
	}

	bool D3D12Backend::Bind()
	{
		if (bindAttempted_) {
			return createFeature_ != nullptr;
		}
		bindAttempted_ = true;
		for (const auto* name : { L"_nvngx.dll", L"nvngx.dll" }) {
			const auto module = GetModuleHandleW(name);
			if (!module) {
				continue;
			}
			const auto resolve = [module](auto& a_function, const char* a_name) {
				a_function = reinterpret_cast<std::remove_reference_t<decltype(a_function)>>(GetProcAddress(module, a_name));
				return a_function != nullptr;
			};
			if (resolve(allocateParameters_, "NVSDK_NGX_D3D12_AllocateParameters") &
				resolve(destroyParameters_, "NVSDK_NGX_D3D12_DestroyParameters") &
				resolve(createFeature_, "NVSDK_NGX_D3D12_CreateFeature") &
				resolve(evaluateFeature_, "NVSDK_NGX_D3D12_EvaluateFeature") &
				resolve(releaseFeature_, "NVSDK_NGX_D3D12_ReleaseFeature")) {
				return true;
			}
			allocateParameters_ = nullptr;
			destroyParameters_ = nullptr;
			createFeature_ = nullptr;
			evaluateFeature_ = nullptr;
			releaseFeature_ = nullptr;
		}
		MarkUnavailable("no initialized NGX core in the process (needs DLSS through Streamline)", NVSDK_NGX_Result_FAIL_NotInitialized);
		return false;
	}

	bool D3D12Backend::Evaluate(ID3D12GraphicsCommandList* a_commandList, const D3D12Parameters& a_parameters)
	{
		if (unavailable_ || !a_commandList || !a_parameters.hudlessColor || !a_parameters.depth || !a_parameters.output ||
			!a_parameters.matrixBuffer || !a_parameters.width || !a_parameters.height || !a_parameters.depthWidth || !a_parameters.depthHeight) {
			return false;
		}
		if (!Bind()) {
			return false;
		}
		if (!parameters_) {
			const auto result = allocateParameters_(&parameters_);
			if (NVSDK_NGX_FAILED(result) || !parameters_) {
				parameters_ = nullptr;
				MarkUnavailable("AllocateParameters failed", result);
				return false;
			}
		}
		auto* p = parameters_;
		if (!feature_ || width_ != a_parameters.width || height_ != a_parameters.height) {
			if (feature_) {
				retired_.push_back(feature_);
				feature_ = nullptr;
			}
			p->Set("Latewarp.Output.Width", a_parameters.width);
			p->Set("Latewarp.Output.Height", a_parameters.height);
			NVSDK_NGX_Handle* handle = nullptr;
			const auto result = createFeature_(a_commandList, kFeature, p, &handle);
			if (NVSDK_NGX_FAILED(result) || !handle) {
				if (handle) {
					retired_.push_back(handle);
				}
				MarkUnavailable("CreateFeature failed; is nvngx_latewarp.dll in Data\\F4SE\\Plugins\\Upscaling\\Streamline?", result);
				return false;
			}
			feature_ = handle;
			width_ = a_parameters.width;
			height_ = a_parameters.height;
			logger::info("[FrameWarp] NVIDIA Frame Warp feature created {}x{}", width_, height_);
		}

		p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
		p->Set("Latewarp.HudlessColor", a_parameters.hudlessColor);
		p->Set("Latewarp.UIColorAlpha", static_cast<ID3D12Resource*>(nullptr));
		p->Set("Depth", a_parameters.depth);
		p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
		p->Set("Latewarp.NoWarpMask", a_parameters.noWarpMask);
		SetSubrect(p, "Latewarp.NoWarpMask", a_parameters.width, a_parameters.height);
		p->Set("Output", a_parameters.output);
		SetSubrect(p, "Latewarp.HudlessColor", a_parameters.width, a_parameters.height);
		SetSubrect(p, "Latewarp.Depth", a_parameters.depthWidth, a_parameters.depthHeight);
		SetSubrect(p, "Latewarp.Output", a_parameters.width, a_parameters.height);
		p->Set("Latewarp.MatrixBuffer", static_cast<void*>(a_parameters.matrixBuffer));
		p->Set("Latewarp.DepthInverted", a_parameters.depthInverted ? 1u : 0u);
		p->Set("Latewarp.EvalFlags", 0u);
		p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
		p->Set("Latewarp.IsRenderedFrame", 0u);
		p->Set("Latewarp.FrameID", ++frameId_);

		constexpr auto readState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		D3D12_RESOURCE_BARRIER barriers[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(a_parameters.hudlessColor, D3D12_RESOURCE_STATE_COMMON, readState),
			CD3DX12_RESOURCE_BARRIER::Transition(a_parameters.depth, D3D12_RESOURCE_STATE_COMMON, readState),
			CD3DX12_RESOURCE_BARRIER::Transition(a_parameters.output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			CD3DX12_RESOURCE_BARRIER::Transition(a_parameters.noWarpMask ? a_parameters.noWarpMask : a_parameters.output, D3D12_RESOURCE_STATE_COMMON, readState)
		};
		const auto barrierCount = static_cast<UINT>(std::size(barriers)) - (a_parameters.noWarpMask ? 0 : 1);
		a_commandList->ResourceBarrier(barrierCount, barriers);
		const auto result = evaluateFeature_(a_commandList, feature_, p, nullptr);
		for (auto& barrier : barriers) {
			std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		}
		a_commandList->ResourceBarrier(barrierCount, barriers);

		if (NVSDK_NGX_FAILED(result)) {
			logger::warn("[FrameWarp] NVIDIA Frame Warp evaluate failed result=0x{:08X}", static_cast<std::uint32_t>(result));
			if (++evaluateFailures_ >= 3) {
				MarkUnavailable("evaluate failed three times", result);
			}
			return false;
		}
		evaluateFailures_ = 0;
		return true;
	}

	void D3D12Backend::ReleaseAll()
	{
		// Process teardown may already have unloaded the core.
		HMODULE core = nullptr;
		const bool alive = releaseFeature_ && GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(releaseFeature_), &core) && core;
		if (alive) {
			for (auto* handle : retired_) {
				releaseFeature_(handle);
			}
			if (feature_) {
				releaseFeature_(feature_);
			}
			if (parameters_) {
				destroyParameters_(parameters_);
			}
		}
		retired_.clear();
		feature_ = nullptr;
		parameters_ = nullptr;
		width_ = height_ = 0;
	}
}
