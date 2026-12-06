#pragma once

// Linux/Proton diagnostics: a small ring of the last cross-device (D3D11 <-> D3D12)
// synchronisation calls, written to the log when the bridge fails. Recording costs
// one mutex and a few stores per call; nothing is logged while everything works.

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>

namespace InteropTrace
{
	enum class Op : std::uint8_t { Signal11, Wait11, Flush11, Signal12, Wait12 };

	struct Event
	{
		std::uint64_t qpc = 0;
		std::uint64_t value = 0;
		std::uint32_t thread = 0;
		std::uint32_t line = 0;
		std::int32_t result = 0;
		Op op = Op::Signal11;
	};

	inline std::mutex mutex;
	// Large enough to still hold the call that hung after seconds of frames queued behind it.
	inline std::array<Event, 8192> ring{};
	inline std::uint64_t count = 0;
	inline std::array<std::uint64_t, 5> lastValue{};
	inline std::array<std::uint32_t, 5> lastThread{};
	inline std::uint32_t anomalies = 0;
	inline std::uint32_t failures = 0;
	// Set by the swap chain once the bridge exists; writes the full state dump.
	inline std::function<void(const char*)> dumpState;

	inline const char* Name(Op a_op)
	{
		switch (a_op) {
		case Op::Signal11: return "D3D11 Signal";
		case Op::Wait11: return "D3D11 Wait";
		case Op::Flush11: return "D3D11 Flush";
		case Op::Signal12: return "D3D12 Signal";
		default: return "D3D12 Wait";
		}
	}

	inline void Record(Op a_op, std::uint32_t a_line, std::uint64_t a_value, HRESULT a_result)
	{
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		const auto thread = GetCurrentThreadId();
		const auto index = static_cast<std::size_t>(a_op);
		bool repeated = false;
		bool threadChanged = false;
		std::uint64_t previous = 0;
		std::uint32_t previousThread = 0;
		bool reportFailure = false;
		{
			std::scoped_lock lock(mutex);
			ring[count++ % ring.size()] = { static_cast<std::uint64_t>(now.QuadPart), a_value, thread, a_line, a_result, a_op };
			previous = lastValue[index];
			previousThread = lastThread[index];
			// A timeline semaphore (what DXVK and vkd3d-proton turn a fence into) must
			// only ever be signalled with a larger value than before.
			repeated = (a_op == Op::Signal11 || a_op == Op::Signal12) && previous != 0 && a_value <= previous;
			threadChanged = previousThread != 0 && previousThread != thread;
			lastValue[index] = a_value;
			lastThread[index] = thread;
			// Failures have their own budget so routine thread-change notes cannot use it up.
			const bool failed = FAILED(a_result) && failures < 16;
			if (failed) ++failures;
			if ((repeated || threadChanged) && anomalies < 64) {
				++anomalies;
			} else {
				repeated = threadChanged = false;
			}
			reportFailure = failed;
		}
		if (repeated) {
			logger::warn("[InteropTrace] {} value {} is not above the previous value {} (line {}, thread {})", Name(a_op), a_value, previous, a_line, thread);
		}
		if (threadChanged) {
			logger::warn("[InteropTrace] {} moved from thread {} to thread {} (line {}, value {})", Name(a_op), previousThread, thread, a_line, a_value);
		}
		if (reportFailure) {
			logger::warn("[InteropTrace] {} failed hr=0x{:08X} (line {}, value {}, thread {})", Name(a_op), static_cast<std::uint32_t>(a_result), a_line, a_value, thread);
			if (dumpState) dumpState("a cross-device sync call failed");
		}
	}

	template <class Context, class Fence>
	HRESULT Signal11(std::uint32_t a_line, const Context& a_context, Fence* a_fence, std::uint64_t a_value)
	{
		const auto result = a_context->Signal(a_fence, a_value);
		Record(Op::Signal11, a_line, a_value, result);
		return result;
	}

	template <class Context, class Fence>
	HRESULT Wait11(std::uint32_t a_line, const Context& a_context, Fence* a_fence, std::uint64_t a_value)
	{
		const auto result = a_context->Wait(a_fence, a_value);
		Record(Op::Wait11, a_line, a_value, result);
		return result;
	}

	template <class Context>
	void Flush11(std::uint32_t a_line, const Context& a_context)
	{
		a_context->Flush();
		Record(Op::Flush11, a_line, 0, S_OK);
	}

	template <class Queue, class Fence>
	HRESULT Signal12(std::uint32_t a_line, const Queue& a_queue, Fence* a_fence, std::uint64_t a_value)
	{
		const auto result = a_queue->Signal(a_fence, a_value);
		Record(Op::Signal12, a_line, a_value, result);
		return result;
	}

	template <class Queue, class Fence>
	HRESULT Wait12(std::uint32_t a_line, const Queue& a_queue, Fence* a_fence, std::uint64_t a_value)
	{
		const auto result = a_queue->Wait(a_fence, a_value);
		Record(Op::Wait12, a_line, a_value, result);
		return result;
	}

	// Writes the bridge state and the last recorded calls. Safe to call repeatedly;
	// only the first three dumps are written.
	template <class Device11, class Device12, class Fence11, class Fence12>
	void Dump(const char* a_reason, const Device11& a_d3d11Device, const Device12& a_d3d12Device,
		const Fence11& a_d3d11ProducerFence, const Fence12& a_d3d12CommandFence)
	{
		static std::uint32_t dumps = 0;
		// Only the newest calls are shown, so a small copy on the stack is enough: nothing is held while the
		// devices are asked or the log is written.
		constexpr std::uint64_t kShown = 96;
		std::array<Event, kShown> copy{};
		std::uint64_t shown = 0;
		std::uint64_t total = 0;
		std::uint64_t lastD3D11Signal = 0;
		std::uint64_t lastD3D12Signal = 0;
		{
			std::scoped_lock lock(mutex);
			if (dumps++ >= 3) return;
			total = count;
			shown = std::min<std::uint64_t>(total, kShown);
			for (std::uint64_t i = 0; i < shown; ++i) copy[i] = ring[(total - shown + i) % ring.size()];
			lastD3D11Signal = lastValue[static_cast<std::size_t>(Op::Signal11)];
			lastD3D12Signal = lastValue[static_cast<std::size_t>(Op::Signal12)];
		}
		LARGE_INTEGER frequency{};
		LARGE_INTEGER now{};
		QueryPerformanceFrequency(&frequency);
		QueryPerformanceCounter(&now);
		logger::error("[InteropTrace] ===== {} =====", a_reason);
		logger::error("[InteropTrace] D3D11 device removed reason=0x{:08X}  D3D12 device removed reason=0x{:08X}",
			a_d3d11Device ? static_cast<std::uint32_t>(a_d3d11Device->GetDeviceRemovedReason()) : 0xFFFFFFFFu,
			a_d3d12Device ? static_cast<std::uint32_t>(a_d3d12Device->GetDeviceRemovedReason()) : 0xFFFFFFFFu);
		logger::error("[InteropTrace] D3D11->D3D12 fence: completed={} last signal attempted={}   D3D12->D3D11 fence: completed={} last signal attempted={}",
			a_d3d11ProducerFence ? a_d3d11ProducerFence->GetCompletedValue() : 0, lastD3D11Signal,
			a_d3d12CommandFence ? a_d3d12CommandFence->GetCompletedValue() : 0, lastD3D12Signal);
		for (std::uint64_t i = 0; i < shown; ++i) {
			const auto& event = copy[i];
			const auto ageMs = static_cast<double>(now.QuadPart - static_cast<LONGLONG>(event.qpc)) * 1000.0 / static_cast<double>(frequency.QuadPart);
			logger::error("[InteropTrace] -{:9.2f} ms  thread {:5}  {:12}  value {:8}  line {:4}  hr=0x{:08X}",
				ageMs, event.thread, Name(event.op), event.value, event.line, static_cast<std::uint32_t>(event.result));
		}
		logger::error("[InteropTrace] ===== end ({} calls recorded in total) =====", total);
		spdlog::default_logger()->flush();
	}

	// Every recorded call, oldest first, without touching a device: safe from any thread, also after the
	// devices are gone. Written once per process (the first failure is the one that matters).
	inline void DumpCalls(const char* a_reason)
	{
		// Guarded by `dumped` (set under `mutex`): exactly one caller ever gets past it, so the static copy
		// (no allocation, no large stack frame) has one user and needs no lock of its own.
		static bool dumped = false;
		static std::array<Event, 8192> copy{};
		std::uint64_t total = 0;
		std::array<std::uint64_t, 5> last{};
		{
			std::scoped_lock lock(mutex);
			if (dumped) return;
			dumped = true;
			copy = ring;
			total = count;
			last = lastValue;
		}
		LARGE_INTEGER frequency{};
		LARGE_INTEGER now{};
		QueryPerformanceFrequency(&frequency);
		QueryPerformanceCounter(&now);
		logger::error("[InteropTrace] ===== all calls: {} =====", a_reason);
		logger::error("[InteropTrace] last values: D3D11 Signal={} D3D11 Wait={} D3D12 Signal={} D3D12 Wait={}",
			last[static_cast<std::size_t>(Op::Signal11)], last[static_cast<std::size_t>(Op::Wait11)],
			last[static_cast<std::size_t>(Op::Signal12)], last[static_cast<std::size_t>(Op::Wait12)]);
		const auto shown = std::min<std::uint64_t>(total, copy.size());
		for (std::uint64_t i = total - shown; i < total; ++i) {
			const auto& event = copy[i % copy.size()];
			const auto ageMs = static_cast<double>(now.QuadPart - static_cast<LONGLONG>(event.qpc)) * 1000.0 / static_cast<double>(frequency.QuadPart);
			logger::error("[InteropTrace] -{:9.2f} ms  thread {:5}  {:12}  value {:8}  line {:4}  hr=0x{:08X}",
				ageMs, event.thread, Name(event.op), event.value, event.line, static_cast<std::uint32_t>(event.result));
		}
		logger::error("[InteropTrace] ===== end of all calls ({} recorded in total) =====", total);
		spdlog::default_logger()->flush();
	}
}
