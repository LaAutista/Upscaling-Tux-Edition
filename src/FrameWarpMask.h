#pragma once

/*
 * The "do not warp" mask for Frame Warp: what the camera holds (arms, weapon) must stay where it is on screen.
 * The game hands over no such mask. First-person geometry is drawn nearer than anything in the world, so the mask
 * is every pixel whose device depth is below [FrameWarp] fFrameWarpMaskDepth. One compute pass, mask at the
 * colour's size whatever the depth's size.
 */

#include <d3dcompiler.h>

namespace FrameWarpMask
{
	struct Pass
	{
		winrt::com_ptr<ID3D12RootSignature> signature;
		winrt::com_ptr<ID3D12PipelineState> pipeline;
		winrt::com_ptr<ID3D12DescriptorHeap> heap;  ///< three descriptors per command context
		bool failed = false;
	};

	inline bool Ensure(ID3D12Device* a_device, Pass& a_pass, std::uint32_t a_slotCount)
	{
		if (a_pass.pipeline) return true;
		if (a_pass.failed) return false;
		a_pass.failed = true;  // cleared on success: one attempt, one log line
		static constexpr char source[] = R"(
Texture2D<float> depth : register(t0);
RWTexture2D<float> mask : register(u0);
RWTexture2D<float> full : register(u1);
cbuffer how : register(b0) { float nearest; uint depthWidth; uint depthHeight; uint unused; };
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint width, height;
	mask.GetDimensions(width, height);
	if (id.x >= width || id.y >= height) return;
	const uint2 source = uint2((id.xy + 0.5f) * float2(depthWidth, depthHeight) / float2(width, height));
	const float value = depth[min(source, uint2(depthWidth - 1, depthHeight - 1))];
	mask[id.xy] = value < nearest ? 1.0f : 0.0f;
	full[id.xy] = value;
}
)";
		winrt::com_ptr<ID3DBlob> shader, errors, serialized;
		if (FAILED(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, shader.put(), errors.put()))) {
			logger::warn("[FrameWarp] mask shader: {}", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no message");
			return false;
		}
		const D3D12_DESCRIPTOR_RANGE ranges[] = {
			{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 },
			{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 1 }
		};
		D3D12_ROOT_PARAMETER parameters[2]{};
		parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters[0].Constants.Num32BitValues = 4;
		parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[1].DescriptorTable = { 2, ranges };  // two ranges, three descriptors
		const D3D12_ROOT_SIGNATURE_DESC description{ 2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE };
		D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
		pipeline.CS = { shader->GetBufferPointer(), shader->GetBufferSize() };
		const D3D12_DESCRIPTOR_HEAP_DESC heap{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, a_slotCount * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
		if (FAILED(D3D12SerializeRootSignature(&description, D3D_ROOT_SIGNATURE_VERSION_1, serialized.put(), errors.put())) ||
			FAILED(a_device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(a_pass.signature.put()))) ||
			FAILED(a_device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(a_pass.heap.put())))) {
			logger::warn("[FrameWarp] mask pass could not be created");
			return false;
		}
		pipeline.pRootSignature = a_pass.signature.get();
		if (FAILED(a_device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(a_pass.pipeline.put())))) {
			logger::warn("[FrameWarp] mask pipeline could not be created");
			return false;
		}
		a_pass.failed = false;
		return true;
	}

	/// Records the mask of a_depth (resting in COMMON) into a_mask and the same depth at the colour's size into
	/// a_full (both created here, resting in COMMON) and returns the mask, or null. a_nearest 0 = an empty mask.
	/// Leaves its own descriptor heap bound on the list.
	inline ID3D12Resource* Record(ID3D12Device* a_device, ID3D12GraphicsCommandList* a_commandList, Pass& a_pass,
		winrt::com_ptr<ID3D12Resource>& a_mask, winrt::com_ptr<ID3D12Resource>& a_full, ID3D12Resource* a_depth, std::uint32_t a_width, std::uint32_t a_height,
		float a_nearest, std::uint32_t a_slot, std::uint32_t a_slotCount)
	{
		if (!a_depth || a_slot >= a_slotCount || !Ensure(a_device, a_pass, a_slotCount)) return nullptr;
		const auto maskDesc = a_mask ? a_mask->GetDesc() : D3D12_RESOURCE_DESC{};
		if (!a_mask || !a_full || maskDesc.Width != a_width || maskDesc.Height != a_height) {
			// This context's previous list has completed, so nothing still reads the old textures.
			a_mask = nullptr;
			a_full = nullptr;
			const auto heap = CD3DX12_HEAP_PROPERTIES(D3D12_HEAP_TYPE_DEFAULT);
			auto desc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R8_UNORM, a_width, a_height, 1, 1, 1, 0, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
			if (FAILED(a_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(a_mask.put())))) return nullptr;
			desc.Format = DXGI_FORMAT_R32_FLOAT;
			if (FAILED(a_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(a_full.put())))) {
				a_mask = nullptr;
				return nullptr;
			}
		}
		const auto depthDesc = a_depth->GetDesc();
		D3D12_SHADER_RESOURCE_VIEW_DESC depthView{};
		depthView.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		depthView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		depthView.Texture2D.MipLevels = 1;
		switch (depthDesc.Format) {
		case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT: depthView.Format = DXGI_FORMAT_R32_FLOAT; break;
		case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_UNORM: depthView.Format = DXGI_FORMAT_R16_UNORM; break;
		default: return nullptr;
		}
		const auto increment = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		auto cpu = a_pass.heap->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += static_cast<SIZE_T>(a_slot) * 3 * increment;
		a_device->CreateShaderResourceView(a_depth, &depthView, cpu);
		cpu.ptr += increment;
		a_device->CreateUnorderedAccessView(a_mask.get(), nullptr, nullptr, cpu);
		cpu.ptr += increment;
		a_device->CreateUnorderedAccessView(a_full.get(), nullptr, nullptr, cpu);
		auto gpu = a_pass.heap->GetGPUDescriptorHandleForHeapStart();
		gpu.ptr += static_cast<UINT64>(a_slot) * 3 * increment;

		D3D12_RESOURCE_BARRIER barriers[] = {
			CD3DX12_RESOURCE_BARRIER::Transition(a_depth, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(a_mask.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			CD3DX12_RESOURCE_BARRIER::Transition(a_full.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		};
		a_commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		ID3D12DescriptorHeap* heaps[] = { a_pass.heap.get() };
		a_commandList->SetDescriptorHeaps(1, heaps);
		a_commandList->SetComputeRootSignature(a_pass.signature.get());
		a_commandList->SetPipelineState(a_pass.pipeline.get());
		const std::uint32_t constants[4] = { std::bit_cast<std::uint32_t>(a_nearest), static_cast<std::uint32_t>(depthDesc.Width), depthDesc.Height, 0 };
		a_commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
		a_commandList->SetComputeRootDescriptorTable(1, gpu);
		a_commandList->Dispatch((a_width + 7) / 8, (a_height + 7) / 8, 1);
		for (auto& barrier : barriers) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		a_commandList->ResourceBarrier(static_cast<UINT>(std::size(barriers)), barriers);
		return a_mask.get();
	}
}
