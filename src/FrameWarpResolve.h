#pragma once

#include "FrameWarpProjection.h"
#include "FrameWarpShaders.h"

#include <d3dcompiler.h>

namespace FrameWarp
{
	struct Parameters
	{
		Projection::Matrix toRender, previousToDisplay;
		Border current, previous;
		float nearest;
		std::uint32_t orbit, currentActive, previousActive;
	};
	static_assert(sizeof(Parameters) == 52 * sizeof(std::uint32_t));

	// One shader-visible slice per fenced slot. Each pass owns its heap as
	// both may run on the same command list before it is submitted.
	template <bool Guides>
	class Resolve
	{
		static constexpr UINT outputs = Guides ? 2 : 1;
		static constexpr UINT stride = 2 + outputs;
		static constexpr UINT words = sizeof(Parameters) / sizeof(std::uint32_t);
		winrt::com_ptr<ID3D12RootSignature> signature;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
		UINT slots = 0;
		bool attempted = false;

		bool Initialize(ID3D12Device* device, UINT count)
		{
			winrt::com_ptr<ID3DBlob> code, error, blob;
			const D3D_SHADER_MACRO defines[] = { { "GUIDES", "1" }, { nullptr, nullptr } };
			if (FAILED(D3DCompile(shader, sizeof(shader) - 1, nullptr, Guides ? defines : nullptr, nullptr,
					"main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.put(), error.put()))) {
				logger::warn("[FrameWarp] resolve shader failed: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "unknown");
				return false;
			}
			const D3D12_DESCRIPTOR_RANGE ranges[] = {
				{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0 },
				{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, outputs, 0, 0, 2 }
			};
			D3D12_ROOT_PARAMETER args[2]{};
			args[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			args[0].Constants.Num32BitValues = words;
			args[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			args[1].DescriptorTable = { 2, ranges };
			const auto sampler = CD3DX12_STATIC_SAMPLER_DESC(0, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT,
				D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
			const D3D12_ROOT_SIGNATURE_DESC desc{ 2, args, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE };
			error = nullptr;
			if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, blob.put(), error.put())) ||
				FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(signature.put()))))
				return false;
			const D3D12_DESCRIPTOR_HEAP_DESC heap{
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count * stride, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
			};
			if (FAILED(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(descriptors.put())))) return false;
			D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
			state.CS = { code->GetBufferPointer(), code->GetBufferSize() };
			state.pRootSignature = signature.get();
			if (FAILED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(pipeline.put())))) return false;
			slots = count;
			return true;
		}

	public:
		// All resources rest in COMMON. The colour pass only writes edge pixels
		// of the runtime output. It never reads the UAV or requires a scene copy.
		bool Record(ID3D12Device* device, ID3D12GraphicsCommandList* list, UINT slot, UINT count,
			const Projection& current, const Projection& previous, ID3D12Resource* depth,
			ID3D12Resource* input, ID3D12Resource* output, ID3D12Resource* motion = nullptr)
		{
			if (!device || !list || slot >= count || !depth || !input || !output || (Guides && !motion)) return false;
			const std::array<ID3D12Resource*, 4> images{ depth, input, output, motion };
			const auto target = output->GetDesc();
			const auto depthFormat = depth->GetDesc().Format;
			if (depthFormat != DXGI_FORMAT_R32_FLOAT && depthFormat != DXGI_FORMAT_R16_UNORM) return false;
			for (UINT i = 0; i < stride; ++i) {
				const auto d = images[i]->GetDesc();
				if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
					d.Width != target.Width || d.Height != target.Height || (i < 2 && (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) ||
					(i >= 2 && !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return false;
			}
			if (!attempted) {
				attempted = true;
				if (!Initialize(device, count)) {
					logger::warn("[FrameWarp] {} resolve unavailable; using the original path", Guides ? "guide" : "edge");
					return false;
				}
				logger::info("[FrameWarp] {} resolve ready {}x{}", Guides ? "guide" : "edge", target.Width, target.Height);
			}
			if (!pipeline || slot >= slots) return false;
			const auto increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto cpu = descriptors->GetCPUDescriptorHandleForHeapStart();
			auto gpu = descriptors->GetGPUDescriptorHandleForHeapStart();
			cpu.ptr += static_cast<SIZE_T>(slot) * stride * increment;
			gpu.ptr += static_cast<UINT64>(slot) * stride * increment;
			std::array<D3D12_RESOURCE_BARRIER, stride> barriers;
			for (UINT i = 0; i < stride; ++i) {
				if (i < 2) device->CreateShaderResourceView(images[i], nullptr, cpu);
				else device->CreateUnorderedAccessView(images[i], nullptr, nullptr, cpu);
				cpu.ptr += increment;
				barriers[i] = CD3DX12_RESOURCE_BARRIER::Transition(images[i], D3D12_RESOURCE_STATE_COMMON,
					i < 2 ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			}
			const Parameters settings{ current.toRender, previous.toDisplay, current.border, previous.border,
				current.nearest, current.orbit, current.active, previous.active };
			list->ResourceBarrier(stride, barriers.data());
			ID3D12DescriptorHeap* heaps[] = { descriptors.get() };
			list->SetDescriptorHeaps(1, heaps);
			list->SetComputeRootSignature(signature.get());
			list->SetPipelineState(pipeline.get());
			list->SetComputeRoot32BitConstants(0, words, &settings, 0);
			list->SetComputeRootDescriptorTable(1, gpu);
			list->Dispatch((static_cast<UINT>(target.Width) + 7) / 8, (target.Height + 7) / 8, 1);
			for (auto& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			list->ResourceBarrier(stride, barriers.data());
			return true;
		}
	};
}
