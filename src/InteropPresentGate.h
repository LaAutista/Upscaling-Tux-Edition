#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <cstdint>

/**
 * Makes vkd3d-proton hand every D3D12 list queued so far to the driver, with a deadline (LinuxSupport.h, 3.).
 *
 * ID3D12DXVKInteropDevice::LockCommandQueue has no time-out: it returns when vkd3d-proton's queue thread has
 * worked through everything queued before the call, and that thread can itself be parked (a wait on a fence
 * nobody feeds any more, a submit stuck in the driver). So the two calls run on a thread of their own and the
 * caller waits for them with a deadline. A drain that misses the deadline is final: every later Run() fails at
 * once, a request the helper has not started yet is dropped, a helper that is inside vkd3d-proton is left
 * where it is (detached, it owns everything it touches; if it got the lock it still gives it back) and the
 * owner treats the bridge as lost.
 */
namespace InteropPresentGate
{
	/// vkd3d-proton's interop interface (include/vkd3d_device_vkd3d_ext.idl); only the D3D12 device of
	/// vkd3d-proton answers to it. The queue passed in must be vkd3d-proton's own object, not a wrapper.
	struct __declspec(uuid("39da4e09-bd1c-4198-9fae-86bbe3be41fd")) __declspec(novtable) IVkd3dInteropDevice : IUnknown
	{
		virtual HRESULT STDMETHODCALLTYPE GetDXGIAdapter(REFIID, void**) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetInstanceExtensions(UINT*, const char**) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetDeviceExtensions(UINT*, const char**) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetDeviceFeatures(const void**) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetVulkanHandles(void**, void**, void**) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetVulkanQueueInfo(ID3D12CommandQueue*, void**, UINT32*) = 0;
		virtual void STDMETHODCALLTYPE GetVulkanImageLayout(ID3D12Resource*, D3D12_RESOURCE_STATES, int*) = 0;
		virtual HRESULT STDMETHODCALLTYPE GetVulkanResourceInfo(ID3D12Resource*, UINT64*, UINT64*) = 0;
		/// Returns, holding the queue's lock, once the queue thread has submitted everything queued before the call.
		virtual HRESULT STDMETHODCALLTYPE LockCommandQueue(ID3D12CommandQueue*) = 0;
		virtual HRESULT STDMETHODCALLTYPE UnlockCommandQueue(ID3D12CommandQueue*) = 0;
	};

	class QueueDrain
	{
	public:
		enum class Result
		{
			kDone,      ///< everything queued before Run() has been submitted
			kFailed,    ///< vkd3d-proton refused the lock or the unlock
			kTimedOut,  ///< no answer within the deadline, now or in an earlier call
		};

		QueueDrain(winrt::com_ptr<IVkd3dInteropDevice> a_device, winrt::com_ptr<ID3D12CommandQueue> a_queue) :
			state(std::make_shared<State>())
		{
			state->device = std::move(a_device);
			state->queue = std::move(a_queue);
			thread = std::thread(Work, state);
		}

		~QueueDrain()
		{
			bool stuck = false;
			{
				std::lock_guard lock(state->mutex);
				state->stop = true;
				stuck = state->timedOut;
			}
			state->wake.notify_all();
			// A helper that never came back from vkd3d-proton cannot be joined. It keeps its own references.
			if (stuck) thread.detach();
			else thread.join();
		}

		QueueDrain(const QueueDrain&) = delete;
		QueueDrain& operator=(const QueueDrain&) = delete;

		Result Run(std::chrono::milliseconds a_deadline)
		{
			std::unique_lock lock(state->mutex);
			if (state->timedOut) return Result::kTimedOut;
			const auto request = ++state->requested;
			state->wake.notify_all();
			if (!state->done.wait_for(lock, a_deadline, [&] { return state->completed >= request; })) {
				state->timedOut = true;
				return Result::kTimedOut;
			}
			return SUCCEEDED(state->result) ? Result::kDone : Result::kFailed;
		}

	private:
		struct State
		{
			std::mutex mutex;
			std::condition_variable wake;  ///< a request arrived or the owner is going away
			std::condition_variable done;  ///< a request was answered
			std::uint64_t requested = 0;
			std::uint64_t completed = 0;
			HRESULT result = S_OK;
			bool stop = false;
			bool timedOut = false;
			winrt::com_ptr<IVkd3dInteropDevice> device;
			winrt::com_ptr<ID3D12CommandQueue> queue;
		};

		static void Work(std::shared_ptr<State> a_state)
		{
			auto& s = *a_state;
			std::unique_lock lock(s.mutex);
			for (;;) {
				s.wake.wait(lock, [&] { return s.stop || s.requested > s.completed; });
				// A request whose caller has already given up is not started any more.
				if (s.stop || s.timedOut) break;
				const auto request = s.requested;
				lock.unlock();
				// Both calls can block: the lock waits for the queue thread, the unlock submits to the driver.
				auto hr = s.device->LockCommandQueue(s.queue.get());
				if (SUCCEEDED(hr)) hr = s.device->UnlockCommandQueue(s.queue.get());
				lock.lock();
				s.result = hr;
				s.completed = request;
				s.done.notify_all();
			}
		}

		std::shared_ptr<State> state;
		std::thread thread;
	};
}
