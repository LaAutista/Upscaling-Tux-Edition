#pragma once

#include <SimpleIni.h>

/**
 * Linux (Wine/Proton) support.
 *
 * On Proton the game's D3D11 device is DXVK and the plugin's D3D12 device is vkd3d-proton: two Vulkan devices.
 * Proton emulates a shared D3D12 fence in win32u (dlls/win32u/vulkan.c): every Signal or Wait a GPU queue makes on
 * the fence becomes a "pending op" with its own Vulkan semaphore, and one helper thread per device turns finished
 * signal ops into the fence value (semaphore_process).
 *
 * 1. Why the shared fences are not signalled from a GPU queue here ([Linux] iInteropFences).
 *    The helper checks a fence's pending signal ops one after the other. When two are outstanding and both finish
 *    between the check of the first and the check of the second, it applies the later value first and the earlier
 *    one on its next pass: the fence value goes BACKWARDS ("resetting semaphore virtual value" with
 *    WINEDEBUG=warn+vulkan). A wait for the later value that is registered after that is never released, the other
 *    device stops, and 5 seconds later DXVK declares the D3D11 device lost. This plugin signals each fence twice per
 *    frame. Reproduced without the game by tests/linux/fence-bridge --mode gpu (Proton 11): 3 of 5 runs end that
 *    way. Not proven: that this is what ended the game sessions that died with the unmodified plugin.
 *    A second cost of the same emulation, measured on NVIDIA 620.85.02 with two plain Vulkan devices
 *    (tests/linux/xdev-semaphore): a waiter on the device that created a semaphore is only woken on a ~10 ms
 *    poll when the signal comes through the other device's handle. The upstream layout puts the fence D3D11 signals
 *    in that direction: 40-50 % of frames lost 10 ms there.
 *    InteropRelay.h avoids both: GPU queues signal private fences only and one thread carries the values across
 *    with CPU calls, which Proton applies immediately and in order.
 *
 * 2. Synchronisation ([Linux] iInteropSync).
 *    DXVK treats a D3D11 submission that has not finished within 5 seconds as a lost device (dxvk_queue.cpp,
 *    "Timeout occured, GPU likely hung"), and ID3D11DeviceContext4::Wait on a fence is such a submission. On Windows
 *    that wait may take as long as it likes.
 *    GPU waits (the default, as on Windows): with the relay one shared fence is left, signalled from the CPU
 *    only, so the out-of-order case of 1. cannot occur. The render thread runs ahead of the GPU as upstream
 *    intends. Two things come with it: the ordering rules of 3. and 4. below, and one known gap: that CPU
 *    signal waits for Proton's helper thread without a deadline (update_sem_poll_wait_processed_locked). If the
 *    helper ever stopped, the relay thread would stay in Signal, the D3D11 wait would not be released and DXVK
 *    would declare the device lost after 5 s. Not seen in any run.
 *    CPU synchronisation (iInteropSync = 2; also what "automatic" picks on Wine/Proton when the relay is
 *    switched off with iInteropFences = 1): the render thread waits on the CPU, with a time-out, for the
 *    plugin's private D3D12 fence, so the D3D11 queue never holds a submission that depends on the other device,
 *    and with the relay no shared fence exists at all. The price: the render thread cannot run ahead of the GPU
 *    across that wait. Measured in the game at 2560x1600: 6.8 ms per frame in that wait, DLAA 53 fps instead of
 *    76, DLSS Performance 72 instead of 100+. It is the fallback if GPU waits misbehave on some setup.
 *
 * 3. The present gate ([Linux] iPresentGate), needed with GPU waits when D3D11 presents (no frame generation).
 *    Seen on NVIDIA 620.85.02 with an X11 window (thread stacks taken during the stall): the
 *    driver's vkQueuePresentKHR (DXVK's submit thread) and a vkQueueSubmit2 of the other Vulkan device (vkd3d's
 *    queue thread, in pthread_mutex_lock inside the driver) stand still together. The reading, not proven without
 *    driver symbols: Present holds a lock of the whole process while it waits for the picture it is asked to
 *    show, and the submit needs that lock. With GPU waits the
 *    D3D11 picture waits for a D3D12 result. vkd3d-proton hands D3D12 work to the driver from its own queue thread,
 *    some time after ExecuteCommandLists. If DXVK reaches Present first, Present waits for a D3D12 submit that
 *    waits for Present's lock; 5 seconds later DXVK declares the D3D11 device lost. This is what froze the game
 *    on the desktop (VKD3D_QUEUE_PROFILE: one vkQueueSubmit2 took 5.1 s), and tests/linux/fence-bridge
 *    --mode relay --present 1 reproduces it in about a minute. It does not happen on gamescope or Xvfb.
 *    The gate: right before the D3D11 Present, ask vkd3d-proton (ID3D12DXVKInteropDevice::LockCommandQueue, its
 *    own interface for exactly this) to finish handing over everything queued so far. After that nothing D3D11
 *    waits for depends on a submit that has not been made. It waits for the D3D11 work the D3D12 lists wait
 *    for, not for the D3D12 results.
 *    The call has no time-out, so it runs on a helper thread and the render thread gives it 5 s
 *    (InteropPresentGate.h). Past that the bridge counts as lost and nothing is presented. The same holds if
 *    vkd3d-proton does not offer or refuses the drain while D3D11 GPU waits are queued: there is no other check
 *    with a time limit, so the plugin stops instead of presenting (use iInteropSync = 2 then).
 *
 * 4. Who presents ([Linux] iPresenter).
 *    The gate keeps the render thread in Present until the GPU has finished the frame's D3D11 scene (vkd3d only
 *    submits the D3D12 list once the D3D11 fence it waits for has been reached), so the thread can no longer
 *    prepare the next frame meanwhile. Measured in the game (2560x1600, SanctuaryExt, gamescope screen; numbers
 *    in LINUX.md): Present.D3D12QueueDrain 5.6 ms per frame with DLAA (67 fps instead of 77), 2.4 ms with DLSS
 *    Quality (86 instead of 102).
 *    With GPU waits the plugin therefore keeps the D3D12 presenter it starts with (upstream uses it for frame
 *    generation and for ENB) instead of changing to the D3D11 one after 30 frames: the last hand-off of a frame
 *    then goes D3D11 -> D3D12, the D3D12 queue thread copies and presents once the D3D11 fence is reached, and
 *    no thread waits. D3D11 never calls Present, so the order the gate enforces cannot go wrong. The gate stays
 *    for the moments D3D11 does present (a change of the frame generation provider).
 *    The mirror image exists and is handled (DX12SwapChain::OrderD3D12PresentBeforeD3D11Wait): vkd3d-proton
 *    makes its window-system calls (Present, re-creating its Vulkan swapchain) on the queue thread, in order
 *    with the command lists. Seen on Xvfb, where vkd3d re-creates its swapchain a few frames in: the queue
 *    thread stays inside the driver's vkDestroySwapchainKHR while DXVK holds a submission that waits for a
 *    D3D12 value queued behind that call, until DXVK's 5 s watchdog (fence-bridge --mode relay --present12 1:
 *    dead within 7 frames, 3 of 3 runs; with CPU waits instead of GPU waits: fine). Both
 *    observations fit one reading, not proven without driver symbols: some window-system calls of the driver
 *    wait for everything the process has submitted, on both Vulkan devices. So with the D3D12 presenter the
 *    first D3D11 GPU wait after a D3D12 Present is preceded by a CPU wait for that Present's own fence value
 *    (signalled right after it; 5 s limit as every CPU wait here). By then the render thread is far into the
 *    next frame and the GPU has usually finished the presented one, so the wait is short or absent; D3D11
 *    commands recorded so far are flushed first. iPresentGate switches both gates.
 *    Not covered: presents a frame generator makes on its own threads.
 *
 * Data/MCM/Settings/Upscaling.ini:
 *   [Linux]
 *   iInteropFences = 0   ; 0 automatic (relay on Wine/Proton), 1 upstream shared fences, 2 always relay
 *   iInteropSync   = 0   ; 0 automatic (GPU waits; CPU on Wine/Proton without the relay), 1 GPU waits, 2 always CPU
 *   iPresentGate   = 0   ; 0 automatic (on with GPU waits on Wine/Proton), 1 off, 2 always on
 *   iPresenter     = 0   ; 0 automatic (D3D12 always with GPU waits on Wine/Proton), 1 upstream choice, 2 D3D12 always
 */
namespace LinuxSupport
{
	inline const char* WineVersion()
	{
		static const char* version = []() -> const char* {
			const auto ntdll = GetModuleHandleW(L"ntdll.dll");
			if (!ntdll) {
				return nullptr;
			}
			using wine_get_version_t = const char*(__cdecl*)();
			const auto getVersion = reinterpret_cast<wine_get_version_t>(GetProcAddress(ntdll, "wine_get_version"));
			return getVersion ? getVersion() : nullptr;
		}();
		return version;
	}

	inline bool IsWine()
	{
		return WineVersion() != nullptr;
	}

	/// Whether fence progress crosses the devices through InteropRelay. Decided once at first use.
	inline bool UseInteropRelay()
	{
		static const bool relay = []() {
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile("Data\\MCM\\Settings\\Upscaling.ini");
			const auto mode = ini.GetLongValue("Linux", "iInteropFences", 0);
			const bool result = mode == 2 || (mode != 1 && IsWine());
			logger::info("[Linux] interop fences={} (iInteropFences={})", result ? "relay" : "shared (upstream)", mode);
			return result;
		}();
		return relay;
	}

	/// Whether the render thread waits on the CPU where upstream queues a GPU wait (see 2. above).
	/// Decided once at first use.
	inline bool InteropCpuSync()
	{
		static const bool cpu = []() {
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile("Data\\MCM\\Settings\\Upscaling.ini");
			const auto mode = ini.GetLongValue("Linux", "iInteropSync", 0);
			// Automatic: GPU waits, except on Wine/Proton with the upstream shared fences (iInteropFences = 1),
			// where a GPU wait can meet the fence value going backwards (see 1.).
			const bool result = mode == 2 || (mode != 1 && IsWine() && !UseInteropRelay());
			logger::info("[Linux] wine={} interop sync={} (iInteropSync={})",
				IsWine() ? WineVersion() : "no", result ? "CPU" : "GPU waits", mode);
			return result;
		}();
		return cpu;
	}

	/// Whether the D3D12 device presents even without frame generation (see 4. above). Decided once at first use.
	inline bool PresentWithD3D12()
	{
		static const bool always = []() {
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile("Data\\MCM\\Settings\\Upscaling.ini");
			const auto mode = ini.GetLongValue("Linux", "iPresenter", 0);
			const bool result = mode == 2 || (mode != 1 && IsWine() && !InteropCpuSync());
			logger::info("[Linux] presenter={} (iPresenter={})", result ? "D3D12 always" : "upstream choice", mode);
			return result;
		}();
		return always;
	}

	/// Whether the D3D12 queue is drained before a D3D11 Present (see 3. above). Decided once at first use.
	inline bool PresentGate()
	{
		static const bool gate = []() {
			CSimpleIniA ini;
			ini.SetUnicode();
			ini.LoadFile("Data\\MCM\\Settings\\Upscaling.ini");
			const auto mode = ini.GetLongValue("Linux", "iPresentGate", 0);
			const bool result = mode == 2 || (mode != 1 && IsWine() && !InteropCpuSync());
			logger::info("[Linux] present gate={} (iPresentGate={})", result ? "on" : "off", mode);
			return result;
		}();
		return gate;
	}
}
