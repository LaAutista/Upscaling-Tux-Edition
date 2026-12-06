#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

/**
 * Copies the progress of one fence into an ID3D12Fence with CPU calls, so that no shared fence is ever signalled
 * from a GPU queue. Used on Wine/Proton (see LinuxSupport.h for the reason).
 *
 *   D3D11 context Signal -> private D3D11 fence --Pump--> private D3D12 fence <- D3D12 queue Wait
 *   D3D12 queue Signal   -> private D3D12 fence --Pump--> shared D3D12 fence  <- D3D11 context Wait (GPU waits only)
 *
 * One thread per direction, so a target only ever moves forward and one value at a time, and a stuck target cannot
 * hold up the other direction. The 100 ms tick is a safety net: progress never depends on an event being delivered.
 *
 * A pump owns its target: when it stops, for whatever reason, it signals the target to UINT64_MAX so that nothing
 * stays blocked on a fence nobody feeds any more. Do not reuse a target after its pump is gone.
 * This is what Direct3D itself does with a shared fence when the device behind it is removed: the fence completes
 * with UINT64_MAX and waiters on the other device are released. As there, work released this way may have run on
 * inputs that were never finished, so `failed` is published BEFORE the release and the owner must check Failed()
 * before it trusts anything that completed afterwards (DX12SwapChain::InteropRelayFailed).
 */
namespace InteropRelay
{
	/// What a pump last did, readable from any thread without touching a device (diagnostics only). The owner
	/// creates one per pump and may keep it longer than the pump.
	struct Status
	{
		struct View
		{
			std::uint64_t sourceSeen = 0;      ///< last valid value read from the source fence
			std::uint64_t copied = 0;          ///< last value delivered to the target
			std::uint64_t signalValue = 0;     ///< value of the last target Signal that was started
			std::uint64_t signalStartQpc = 0;  ///< when it was started (0: never)
			std::uint64_t signalEndQpc = 0;    ///< when it returned; 0 while the call is still inside
			bool coherent = false;             ///< false: the pump kept changing it while it was read
		};

		/// One writer (the pump). The sequence is odd while the fields are being written. Every access in this
		/// struct is sequentially consistent on purpose: with one total order over the counter and the fields, an
		/// unchanged even counter around the reads proves that no write happened in between. (A few stores per
		/// frame; not worth a weaker ordering.)
		template <class Change>
		void Update(Change&& a_change)
		{
			sequence.fetch_add(1, std::memory_order_seq_cst);
			View next = Load();
			a_change(next);
			sourceSeen.store(next.sourceSeen, std::memory_order_seq_cst);
			copied.store(next.copied, std::memory_order_seq_cst);
			signalValue.store(next.signalValue, std::memory_order_seq_cst);
			signalStartQpc.store(next.signalStartQpc, std::memory_order_seq_cst);
			signalEndQpc.store(next.signalEndQpc, std::memory_order_seq_cst);
			sequence.fetch_add(1, std::memory_order_seq_cst);
		}

		/// Any thread. All fields belong to the same moment when `coherent` is set.
		View Read() const
		{
			View view;
			for (int attempt = 0; attempt < 64; ++attempt) {
				const auto before = sequence.load(std::memory_order_seq_cst);
				view = Load();
				if (!(before & 1) && sequence.load(std::memory_order_seq_cst) == before) {
					view.coherent = true;
					return view;
				}
				std::this_thread::yield();
			}
			view.coherent = false;
			return view;
		}

	private:
		View Load() const
		{
			View view;
			view.sourceSeen = sourceSeen.load(std::memory_order_seq_cst);
			view.copied = copied.load(std::memory_order_seq_cst);
			view.signalValue = signalValue.load(std::memory_order_seq_cst);
			view.signalStartQpc = signalStartQpc.load(std::memory_order_seq_cst);
			view.signalEndQpc = signalEndQpc.load(std::memory_order_seq_cst);
			return view;
		}

		std::atomic<std::uint64_t> sequence{ 0 };
		std::atomic<std::uint64_t> sourceSeen{ 0 };
		std::atomic<std::uint64_t> copied{ 0 };
		std::atomic<std::uint64_t> signalValue{ 0 };
		std::atomic<std::uint64_t> signalStartQpc{ 0 };
		std::atomic<std::uint64_t> signalEndQpc{ 0 };
	};

	/// Called at most once by a pump that stops because of a failure, on a thread of its own, with what it was
	/// given at construction only: it must own what it captures and never touch the pump's owner.
	using FailureNote = std::function<void(const char* a_name, const char* a_reason)>;

	template <class Source>
	class Pump
	{
	public:
		/// Returns the removal reason of the devices behind the two fences. It must own what it captures: a worker
		/// that had to be left behind (see the destructor) may still call it.
		using DeviceCheck = std::function<HRESULT()>;

		/// Throws when the events or the thread cannot be created: the pump either runs or does not exist.
		Pump(const char* a_name, Source* a_source, ID3D12Fence* a_target, DeviceCheck a_removedReason,
			std::shared_ptr<Status> a_status = nullptr, FailureNote a_failureNote = nullptr) :
			state(std::make_shared<State>())
		{
			state->name = a_name;
			state->status = a_status ? std::move(a_status) : std::make_shared<Status>();
			state->failureNote = std::move(a_failureNote);
			state->source.copy_from(a_source);
			state->target.copy_from(a_target);
			state->removedReason = std::move(a_removedReason);
			state->progress = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!state->progress) {
				DX::ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));
			}
			state->wake.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
			if (!state->wake) {
				const auto error = GetLastError();
				CloseHandle(state->progress);  // nothing has been registered on it yet
				state->progress = nullptr;
				DX::ThrowIfFailed(HRESULT_FROM_WIN32(error));
			}
			try {
				thread = std::thread(Run, state);
			} catch (...) {
				CloseHandle(state->progress);  // nothing has been registered on it yet
				state->progress = nullptr;
				throw;
			}
			SetThreadPriority(thread.native_handle(), THREAD_PRIORITY_ABOVE_NORMAL);
		}

		~Pump()
		{
			state->stop.store(true, std::memory_order_release);
			SetEvent(state->wake.get());
			// A CPU Signal on a shared fence waits for Proton's helper thread without a deadline. Never let a
			// stuck worker hang its owner: it keeps its own references, so it can be left behind.
			if (WaitForSingleObject(thread.native_handle(), 2000) == WAIT_OBJECT_0) {
				thread.join();
			} else {
				logger::error("[InteropRelay] {} did not stop within 2 s; leaving it behind", state->name);
				thread.detach();
			}
		}

		Pump(const Pump&) = delete;
		Pump& operator=(const Pump&) = delete;

		/// The owner polls this; the worker never calls back into the owner, so a worker that outlived its
		/// owner cannot touch a bridge it does not belong to.
		bool Failed() const { return state->failed.load(std::memory_order_acquire); }

	private:
		struct State
		{
			const char* name = "";
			winrt::com_ptr<Source> source;
			winrt::com_ptr<ID3D12Fence> target;
			DeviceCheck removedReason;
			std::shared_ptr<Status> status;  // never null
			FailureNote failureNote;         // set before the worker starts, never changed
			// Never closed once the worker runs. The fence delivers SetEvent from a thread of its own, some time
			// after its counter moved, and a registration cannot be cancelled: a closed handle could be reused
			// and that late SetEvent would wake a stranger. One handle per pump for the life of the process.
			HANDLE progress = nullptr;
			winrt::handle wake;
			std::atomic_bool stop{ false };
			std::atomic_bool failed{ false };
		};

		static std::uint64_t Now()
		{
			LARGE_INTEGER now{};
			QueryPerformanceCounter(&now);
			return static_cast<std::uint64_t>(now.QuadPart);
		}

		static void Run(std::shared_ptr<State> a_state)
		{
			auto& s = *a_state;
			const HANDLE handles[] = { s.progress, s.wake.get() };
			// 20 consecutive failed calls, 10 ms apart, end the pump instead of leaving waiters hanging silently.
			constexpr unsigned kMaxFailures = 20;
			UINT64 copied = 0, armed = 0, seen = 0;
			unsigned failures = 0;
			const char* reason = nullptr;
			while (!s.stop.load(std::memory_order_acquire)) {
				// A fence of a lost device may simply stop moving (DXVK then reports 0), so ask the devices.
				if (s.removedReason && FAILED(s.removedReason())) {
					reason = "a device was removed";
					break;
				}
				const auto done = s.source->GetCompletedValue();
				if (done == UINT64_MAX) {
					reason = "source fence reports device removal";
					break;
				}
				if (done != seen) {
					seen = done;
					s.status->Update([&](Status::View& v) { v.sourceSeen = done; });
				}
				bool retry = false;
				if (done > copied) {
					// Start and return are recorded apart: on Proton a CPU Signal on a shared fence waits for a
					// helper thread without a deadline, and a pump that never comes back cannot report it.
					s.status->Update([&](Status::View& v) { v.signalValue = done; v.signalStartQpc = Now(); v.signalEndQpc = 0; });
					const auto result = s.target->Signal(done);
					if (SUCCEEDED(result)) {
						copied = done;  // only a delivered value counts
					}
					s.status->Update([&](Status::View& v) { v.signalEndQpc = Now(); v.copied = copied; });
					if (FAILED(result)) {
						retry = true;
						logger::error("[InteropRelay] {} Signal({}) failed result=0x{:08X}", s.name, done, static_cast<uint32_t>(result));
					}
				}
				if (!retry && armed != copied + 1) {
					// Fires at once when the value has already been reached.
					const auto result = s.source->SetEventOnCompletion(copied + 1, s.progress);
					if (SUCCEEDED(result)) {
						armed = copied + 1;
					} else {
						retry = true;
						logger::error("[InteropRelay] {} SetEventOnCompletion({}) failed result=0x{:08X}", s.name, copied + 1, static_cast<uint32_t>(result));
					}
				}
				if (retry) {
					if (++failures >= kMaxFailures) {
						reason = "fence calls keep failing";
						break;
					}
				} else {
					failures = 0;
				}
				if (WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, FALSE, retry ? 10 : 100) == WAIT_FAILED) {
					logger::error("[InteropRelay] {} wait failed error={}", s.name, GetLastError());
					reason = "waiting on the events failed";
					break;
				}
			}
			if (reason) {
				// Published first: nothing below may delay it or the release of the waiters.
				s.failed.store(true, std::memory_order_release);
				// The record of what led here is written by a thread of its own: thousands of log lines must
				// not stand between a failure and the release, and the release itself may block (see above).
				if (s.failureNote) {
					try {
						std::thread([note = s.failureNote, name = s.name, reason] {
							try {
								note(name, reason);
							} catch (...) {
							}
						}).detach();
					} catch (...) {
					}
				}
			}
			// Nothing will ever move the target again. A queue wait that is already submitted on it would
			// block that queue for good (vkd3d waits without a time-out), so release every waiter, present and
			// future. The owner treats the bridge as lost (failure) or has replaced the fences (stop).
			const auto released = s.target->Signal(UINT64_MAX);
			if (FAILED(released)) {
				logger::error("[InteropRelay] {} could not release the waiters result=0x{:08X}", s.name, static_cast<uint32_t>(released));
			}
			if (reason) {
				logger::error("[InteropRelay] {} stopped: {} (copied={})", s.name, reason, copied);
			}
		}

		std::shared_ptr<State> state;
		std::thread thread;
	};
}
