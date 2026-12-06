// Standalone reproduction of the upscaler's D3D11 <-> D3D12 shared-fence bridge (no game, no DLSS).
// Runs the same per-frame hand-off as fo4test 1.8.1's native-presentation path as fast as it can
// and reports any hand-off that takes longer than --stall-ms.
//   fence_bridge.exe [--seconds S] [--ahead K] [--mode gpu|cpu|kick|relay|relaycpu] [--work W] [--stall-ms MS]
// mode relay   : the mod's InteropRelay pumps (its real header is compiled in), D3D11 GPU waits
// mode relaycpu: the same with the CPU waiting on the private D3D12 fence; no shared fence exists (the mod's default)
// Every frame also passes a changing pixel D3D11 -> D3D12 -> D3D11 through shared textures, once behind each of the
// two signals, and checks it: a fence that is released early shows up as a stale pixel ("payload errors").
// mode gpu : D3D11 waits for D3D12 on the GPU (ID3D11DeviceContext4::Wait), as stock 1.8.1 does
// mode cpu : the CPU waits for the D3D12 fence before D3D11 continues (the first Linux fix)
// mode kick: GPU waits, plus a helper thread that re-arms a D3D12 fence event every few ms
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <algorithm>
#include <memory>
#include <winrt/base.h>

// What the mod's precompiled header gives InteropRelay.h.
namespace logger { template <class... A> void error(const char* a_format, A&&...) { std::printf("[mod log] error: %s\n", a_format); } }
namespace DX { inline void ThrowIfFailed(HRESULT a_result) { if (FAILED(a_result)) { std::printf("ThrowIfFailed 0x%08lX\n", (unsigned long)a_result); std::fflush(stdout); std::exit(2); } } }
#include "../../../src/InteropRelay.h"
#include "../../../src/InteropPresentGate.h"

#define CHECK(expr) do { HRESULT hr_ = (expr); if (FAILED(hr_)) { std::printf("FAILED 0x%08lX at line %d: %s\n", (unsigned long)hr_, __LINE__, #expr); std::fflush(stdout); std::exit(2); } } while (0)

static double NowMs()
{
	static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
	LARGE_INTEGER t; QueryPerformanceCounter(&t);
	return 1000.0 * double(t.QuadPart) / double(freq.QuadPart);
}

int main(int argc, char** argv)
{
	double seconds = 60; int ahead = 3; int work = 4; double stallMs = 300; const char* mode = "gpu"; int kickMs = 2;
	int gap = 1; int work12b = -1; int paceUs = 0; int watch = 1; const char* inOwner = "d3d12"; int skipWait12 = 0; double failAfter = 0;
	int present = -1; int present12 = -1; int present12Gate = 0; int winW = 640, winH = 400; int presentGate = 0;
	for (int i = 1; i + 1 < argc; i += 2) {
		if (!std::strcmp(argv[i], "--seconds")) seconds = std::atof(argv[i + 1]);
		else if (!std::strcmp(argv[i], "--ahead")) ahead = std::atoi(argv[i + 1]);
		else if (!std::strcmp(argv[i], "--work")) work = std::atoi(argv[i + 1]);
		else if (!std::strcmp(argv[i], "--stall-ms")) stallMs = std::atof(argv[i + 1]);
		else if (!std::strcmp(argv[i], "--mode")) mode = argv[i + 1];
		else if (!std::strcmp(argv[i], "--kick-ms")) kickMs = std::atoi(argv[i + 1]);
		else if (!std::strcmp(argv[i], "--in-owner")) inOwner = argv[i + 1];              // which device CREATES the fence D3D11 signals: d3d12 (as the mod does) or d3d11
		else if (!std::strcmp(argv[i], "--gap")) gap = std::atoi(argv[i + 1]);          // D3D11 copies between the two signals of a frame (0 = back to back)
		else if (!std::strcmp(argv[i], "--work12b")) work12b = std::atoi(argv[i + 1]);  // D3D12 copies in the second (composite) list; -1 = same as --work
		else if (!std::strcmp(argv[i], "--pace-us")) paceUs = std::atoi(argv[i + 1]);   // random 0..N microsecond pause per frame (lets the queues run dry)
		else if (!std::strcmp(argv[i], "--skip-wait12")) skipWait12 = std::atoi(argv[i + 1]); // 1 = D3D12 does NOT wait for D3D11 (proves the payload check notices)
		else if (!std::strcmp(argv[i], "--fail-after")) failAfter = std::atof(argv[i + 1]); // seconds until the pumps are told a device was removed (shows the failure note)
		else if (!std::strcmp(argv[i], "--present")) present = std::atoi(argv[i + 1]);  // D3D11 presents to a real window every frame with this sync interval (-1 = no window)
		else if (!std::strcmp(argv[i], "--present12")) present12 = std::atoi(argv[i + 1]); // the D3D12 device presents (the mod's frame-generation presenter, here without a generator): D3D11 never calls Present
		else if (!std::strcmp(argv[i], "--present12-gate")) present12Gate = std::atoi(argv[i + 1]); // with --present12, before a frame's first D3D11 wait for D3D12: 1 = the D3D12 queue is drained (the previous Present included), 2 = CPU wait for the previous Present's fence value (the mod's form)
		else if (!std::strcmp(argv[i], "--present-gate")) presentGate = std::atoi(argv[i + 1]); // 1 = the CPU waits for this frame's D3D12 result before Present is called
		else if (!std::strcmp(argv[i], "--win")) { winW = std::atoi(argv[i + 1]); winH = winW * 5 / 8; }
		else if (!std::strcmp(argv[i], "--watch")) watch = std::atoi(argv[i + 1]);      // 1 = a thread watches the fence values for going backwards
	}
	const bool relayMode = !std::strncmp(mode, "relay", 5);
	const bool cpuMode = !std::strcmp(mode, "cpu") || !std::strcmp(mode, "relaycpu");
	const bool kickMode = !std::strcmp(mode, "kick");
	std::setvbuf(stdout, nullptr, _IONBF, 0);

	// --- D3D11 (DXVK under Proton) ---
	ID3D11Device* dev11base = nullptr; ID3D11DeviceContext* ctxBase = nullptr;
	const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
	CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev11base, nullptr, &ctxBase));
	ID3D11Device5* dev11 = nullptr; ID3D11DeviceContext4* ctx = nullptr;
	CHECK(dev11base->QueryInterface(IID_PPV_ARGS(&dev11)));
	CHECK(ctxBase->QueryInterface(IID_PPV_ARGS(&ctx)));
	D3D11_TEXTURE2D_DESC td{}; td.Width = 2560; td.Height = 1600; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	ID3D11Texture2D* texA = nullptr; ID3D11Texture2D* texB = nullptr;
	CHECK(dev11->CreateTexture2D(&td, nullptr, &texA)); CHECK(dev11->CreateTexture2D(&td, nullptr, &texB));
	ID3D11Fence* done11 = nullptr;                      // private to D3D11: marks a finished frame
	CHECK(dev11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&done11)));

	// --- optional: a window the D3D11 device presents to, as the game does ---
	IDXGISwapChain1* swap = nullptr; HWND hwnd = nullptr; UINT presentFlags = 0;
	if (present >= 0 && present12 >= 0) { std::printf("--present and --present12 exclude each other\n"); return 2; }
	if (present >= 0 || present12 >= 0) {
		WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"fence_bridge";
		RegisterClassW(&wc);
		hwnd = CreateWindowExW(WS_EX_NOACTIVATE, L"fence_bridge", L"fence_bridge test (safe to ignore)", WS_POPUP | WS_VISIBLE, 0, 0, winW, winH, nullptr, nullptr, wc.hInstance, nullptr);
		ShowWindow(hwnd, SW_SHOWNOACTIVATE);
	}
	if (present >= 0) {
		IDXGIDevice* dxgiDev = nullptr; IDXGIAdapter* adapter = nullptr; IDXGIFactory2* factory = nullptr;
		CHECK(dev11->QueryInterface(IID_PPV_ARGS(&dxgiDev))); CHECK(dxgiDev->GetAdapter(&adapter)); CHECK(adapter->GetParent(IID_PPV_ARGS(&factory)));
		DXGI_SWAP_CHAIN_DESC1 sc{}; sc.Width = winW; sc.Height = winH; sc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sc.SampleDesc.Count = 1;
		sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sc.BufferCount = 2; sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		if (present == 0) { sc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; presentFlags = DXGI_PRESENT_ALLOW_TEARING; }
		CHECK(factory->CreateSwapChainForHwnd(dev11, hwnd, &sc, nullptr, nullptr, &swap));
	}

	// --- D3D12 (vkd3d-proton under Proton) ---
	ID3D12Device* dev12 = nullptr;
	CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev12)));
	D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ID3D12CommandQueue* queue = nullptr; CHECK(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
	const int ring = 64;
	std::vector<ID3D12CommandAllocator*> allocs(ring); std::vector<UINT64> allocValue(ring, 0);
	for (auto& a : allocs) CHECK(dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
	ID3D12GraphicsCommandList* list = nullptr;
	CHECK(dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0], nullptr, IID_PPV_ARGS(&list))); CHECK(list->Close());
	D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = 2560; rd.Height = 1600; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
	ID3D12Resource* resA = nullptr; ID3D12Resource* resB = nullptr;
	CHECK(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&resA)));
	CHECK(dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&resB)));

	// --- optional: the D3D12 queue presents to the window (the mod's proxy swapchain) ---
	IDXGISwapChain3* swap12 = nullptr; ID3D12Resource* back12[3] = {}; UINT64 slotValue[3] = {}; UINT present12Flags = 0;
	if (present12 >= 0) {
		IDXGIFactory2* factory = nullptr; CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
		DXGI_SWAP_CHAIN_DESC1 sc{}; sc.Width = winW; sc.Height = winH; sc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sc.SampleDesc.Count = 1;
		sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sc.BufferCount = 3; sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		if (present12 == 0) { sc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING; present12Flags = DXGI_PRESENT_ALLOW_TEARING; }
		IDXGISwapChain1* s1 = nullptr; CHECK(factory->CreateSwapChainForHwnd(queue, hwnd, &sc, nullptr, nullptr, &s1));
		CHECK(s1->QueryInterface(IID_PPV_ARGS(&swap12))); s1->Release();
		for (UINT i = 0; i < 3; ++i) CHECK(swap12->GetBuffer(i, IID_PPV_ARGS(&back12[i])));
	}

	// --- payload: two pairs of textures shared by both devices, as the mod shares its inputs and outputs ---
	struct Payload { ID3D11Texture2D* a11 = nullptr; ID3D11RenderTargetView* rtv = nullptr; ID3D11Texture2D* b11 = nullptr; ID3D12Resource* a12 = nullptr; ID3D12Resource* b12 = nullptr; std::vector<ID3D11Texture2D*> staging; };
	const int kStaging = 32; Payload pay[3];   // [2].a is the frame D3D11 hands to the D3D12 presenter (--present12)
	for (auto& p : pay) {
		const auto makeShared = [&](ID3D11Texture2D** t11, ID3D12Resource** r12) {
			D3D11_TEXTURE2D_DESC d{}; d.Width = 64; d.Height = 64; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			CHECK(dev11->CreateTexture2D(&d, nullptr, t11));
			IDXGIResource1* r = nullptr; CHECK((*t11)->QueryInterface(IID_PPV_ARGS(&r)));
			HANDLE h = nullptr; CHECK(r->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h)); r->Release();
			CHECK(dev12->OpenSharedHandle(h, IID_PPV_ARGS(r12))); CloseHandle(h);
		};
		makeShared(&p.a11, &p.a12); makeShared(&p.b11, &p.b12);
		CHECK(dev11->CreateRenderTargetView(p.a11, nullptr, &p.rtv));
		D3D11_TEXTURE2D_DESC sd{}; sd.Width = 1; sd.Height = 1; sd.MipLevels = 1; sd.ArraySize = 1; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
		sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		p.staging.resize(kStaging); for (auto& t : p.staging) CHECK(dev11->CreateTexture2D(&sd, nullptr, &t));
	}

	// --- the two shared fences, created exactly as the mod does ---
	ID3D12Fence* in12 = nullptr; ID3D12Fence* cmd12 = nullptr;      // "d3d12Fence" (D3D11 signals) and "commandFence" (D3D12 signals)
	ID3D11Fence* in11 = nullptr; ID3D11Fence* cmd11 = nullptr;
	const bool inOwner11 = !std::strcmp(inOwner, "d3d11");
	ID3D12Fence* cmd12Shared = nullptr;
	if (relayMode) {
		CHECK(dev11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&in11)));
		CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&in12)));
		CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cmd12)));
		if (!cpuMode) {
			HANDLE h = nullptr;
			CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&cmd12Shared)));
			CHECK(dev12->CreateSharedHandle(cmd12Shared, nullptr, GENERIC_ALL, nullptr, &h)); CHECK(dev11->OpenSharedFence(h, IID_PPV_ARGS(&cmd11))); CloseHandle(h);
		}
	} else if (inOwner11) {
		// The device that signals a fence creates it; the device that waits on it opens it.
		HANDLE h = nullptr;
		CHECK(dev11->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&in11)));
		CHECK(in11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h));
		CHECK(dev12->OpenSharedHandle(h, IID_PPV_ARGS(&in12))); CloseHandle(h);
	} else {
		HANDLE h = nullptr;
		CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&in12)));
		CHECK(dev12->CreateSharedHandle(in12, nullptr, GENERIC_ALL, nullptr, &h)); CHECK(dev11->OpenSharedFence(h, IID_PPV_ARGS(&in11))); CloseHandle(h);
	}
	if (!relayMode) {
		CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&cmd12)));
		HANDLE h = nullptr; CHECK(dev12->CreateSharedHandle(cmd12, nullptr, GENERIC_ALL, nullptr, &h)); CHECK(dev11->OpenSharedFence(h, IID_PPV_ARGS(&cmd11))); CloseHandle(h);
	}

	if (work12b < 0) work12b = work;
	std::printf("fence_bridge: mode=%s in-owner=%s ahead=%d work=%d gap=%d work12b=%d pace-us=%d watch=%d seconds=%.0f stall-ms=%.0f\n", mode, inOwner, ahead, work, gap, work12b, paceUs, watch, seconds, stallMs);

	std::atomic<bool> stop{ false };
	std::atomic<UINT64> rewinds{ 0 };
	std::unique_ptr<InteropRelay::Pump<ID3D11Fence>> producerRelay;
	std::unique_ptr<InteropRelay::Pump<ID3D12Fence>> commandRelay;
	if (relayMode) {
		const double failAt = failAfter > 0 ? NowMs() + failAfter * 1000 : 0;
		const auto removedReason = [dev11, dev12, failAt]() -> HRESULT { if (failAt > 0 && NowMs() >= failAt) return E_FAIL; const auto r = dev11->GetDeviceRemovedReason(); return FAILED(r) ? r : dev12->GetDeviceRemovedReason(); };
		const auto status11 = std::make_shared<InteropRelay::Status>(); const auto status12 = std::make_shared<InteropRelay::Status>();
		const InteropRelay::FailureNote note = [status11, status12](const char* a_name, const char* a_reason) {
			const auto show = [](const char* n, const InteropRelay::Status& st) { const auto v = st.Read(); std::printf("[failure note] %s: seen=%llu copied=%llu signal=%llu start=%llu end=%llu\n", n, (unsigned long long)v.sourceSeen, (unsigned long long)v.copied, (unsigned long long)v.signalValue, (unsigned long long)v.signalStartQpc, (unsigned long long)v.signalEndQpc); };
			std::printf("[failure note] %s failed: %s (thread %lu)\n", a_name, a_reason, GetCurrentThreadId()); show("11->12", *status11); show("12->11", *status12); std::fflush(stdout);
		};
		const auto startPumps = [&] {
			producerRelay = std::make_unique<InteropRelay::Pump<ID3D11Fence>>("D3D11->D3D12", in11, in12, removedReason, status11, note);
			if (cmd12Shared) commandRelay = std::make_unique<InteropRelay::Pump<ID3D12Fence>>("D3D12->D3D11", cmd12, cmd12Shared, removedReason, status12, note);
		};
		// Start-up and shutdown are exercised too, on fences of their own: a pump leaves its target at UINT64_MAX.
		const double t0 = NowMs();
		for (int i = 0; i < 200; ++i) {
			ID3D11Fence* s11 = nullptr; ID3D12Fence* s12 = nullptr; ID3D12Fence* t12 = nullptr;
			CHECK(dev11->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&s11))); CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s12))); CHECK(dev12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&t12)));
			{
				InteropRelay::Pump<ID3D11Fence> one("cycle 11->12", s11, s12, removedReason); InteropRelay::Pump<ID3D12Fence> two("cycle 12->12", s12, t12, removedReason);
				if (i & 1) Sleep(1);
			}
			if (s12->GetCompletedValue() != UINT64_MAX || t12->GetCompletedValue() != UINT64_MAX) { std::printf("CYCLE %d: target not released\n", i); std::exit(2); }
			s11->Release(); s12->Release(); t12->Release();
		}
		std::printf("relay start/stop x200: %.0f ms, every target released\n", NowMs() - t0);
		startPumps();
	}
	std::thread kicker;
	if (kickMode) {
		kicker = std::thread([&] {
			HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			while (!stop.load()) {
				// Registers a new CPU wait on the D3D12 side for the next value: this makes Proton's
				// fence helper thread re-check its state.
				cmd12->SetEventOnCompletion(cmd12->GetCompletedValue() + 1, ev);
				WaitForSingleObject(ev, kickMs);
			}
			CloseHandle(ev);
		});
	}

	// Per-frame timestamps: when each step was requested (main thread) and first seen complete (observer thread).
	const size_t kRing = 1u << 20; const size_t kMask = kRing - 1;
	std::vector<double> tSigA(kRing), tSigB(kRing), tInA(kRing), tCmdA(kRing), tInB(kRing), tCmdB(kRing), tDone(kRing);
	std::atomic<UINT64> submitted{ 0 };
	std::thread observer;
	if (watch == 2) {
		observer = std::thread([&] {
			UINT64 in = 0, cmd = 0, done = 0;
			while (!stop.load()) {
				const UINT64 vi = in12->GetCompletedValue(); const UINT64 vc = cmd12->GetCompletedValue(); const UINT64 vd = done11->GetCompletedValue();
				const double t = NowMs();
				if (vi < in || vc < cmd) { ++rewinds; }
				for (UINT64 v = in + 1; v <= vi; ++v) { const UINT64 f = (v - 1) / 2; ((v & 1) ? tInA : tInB)[f & kMask] = t; }
				for (UINT64 v = cmd + 1; v <= vc; ++v) { const UINT64 f = (v - 1) / 2; ((v & 1) ? tCmdA : tCmdB)[f & kMask] = t; }
				for (UINT64 v = done + 1; v <= vd; ++v) tDone[(v - 1) & kMask] = t;
				if (vi > in) in = vi;
				if (vc > cmd) cmd = vc;
				if (vd > done) done = vd;
			}
		});
	}
	// A D3D12 fence never goes backwards unless someone signals a lower value, and this program never does.
	std::thread watcher;
	if (watch == 1) {
		watcher = std::thread([&] {
			UINT64 lastIn = 0, lastCmd = 0; unsigned printed = 0;
			while (!stop.load()) {
				const UINT64 vi = in12->GetCompletedValue(), vc = cmd12->GetCompletedValue();
				if (vi < lastIn) { ++rewinds; if (printed++ < 20) std::printf("[%9.1f ms] REWIND input fence %llu -> %llu\n", NowMs(), (unsigned long long)lastIn, (unsigned long long)vi); }
				if (vc < lastCmd) { ++rewinds; if (printed++ < 20) std::printf("[%9.1f ms] REWIND command fence %llu -> %llu\n", NowMs(), (unsigned long long)lastCmd, (unsigned long long)vc); }
				lastIn = vi; lastCmd = vc;
			}
		});
	}
	HANDLE cpuEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	int allocIndex = 0; UINT64 stalls = 0; double worstMs = 0; double sumOver = 0;
	auto report = [&](const char* what, UINT64 frame, double waited) {
		std::printf("[%9.1f ms] %s frame=%llu waited=%.0f ms | done11=%llu in(d3d11 view)=%llu in(d3d12 view)=%llu cmd(d3d11 view)=%llu cmd(d3d12 view)=%llu | removed11=0x%08lX removed12=0x%08lX\n",
			NowMs(), what, (unsigned long long)frame, waited,
			(unsigned long long)done11->GetCompletedValue(), (unsigned long long)in11->GetCompletedValue(), (unsigned long long)in12->GetCompletedValue(),
			(unsigned long long)(cmd11 ? cmd11->GetCompletedValue() : 0), (unsigned long long)cmd12->GetCompletedValue(),
			(unsigned long)dev11->GetDeviceRemovedReason(), (unsigned long)dev12->GetDeviceRemovedReason());
	};
	// Blocks until pred() holds; reports when that takes longer than stallMs. Returns false if a device was lost.
	auto waitFor = [&](auto pred, const char* what, UINT64 frame) -> bool {
		const double t0 = NowMs(); double nextReport = stallMs; bool stalled = false; unsigned spins = 0;
		while (!pred()) {
			if (++spins > 200) Sleep(0);
			const double waited = NowMs() - t0;
			if (waited >= nextReport) {
				stalled = true; report(what, frame, waited); nextReport += 1000;
				if (FAILED(dev11->GetDeviceRemovedReason()) || FAILED(dev12->GetDeviceRemovedReason())) { std::printf("DEVICE LOST during %s\n", what); return false; }
				if (waited > 30000) { std::printf("GAVE UP after 30 s in %s\n", what); return false; }
			}
		}
		if (stalled) {
			const double waited = NowMs() - t0; ++stalls; sumOver += waited; if (waited > worstMs) worstMs = waited;
			std::printf("[%9.1f ms] RESOLVED %s frame=%llu after %.0f ms\n", NowMs(), what, (unsigned long long)frame, waited);
		}
		return true;
	};
	auto barrier = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
		D3D12_RESOURCE_BARRIER bd{}; bd.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; bd.Transition.pResource = r; bd.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		bd.Transition.StateBefore = from; bd.Transition.StateAfter = to; list->ResourceBarrier(1, &bd);
	};
	auto exec12 = [&](UINT64 signalValue, UINT64 frame, int copies, int payload) -> bool {
		const int i = allocIndex; allocIndex = (allocIndex + 1) % ring;
		if (!waitFor([&] { return cmd12->GetCompletedValue() >= allocValue[i]; }, "allocator reuse", frame)) return false;
		CHECK(allocs[i]->Reset()); CHECK(list->Reset(allocs[i], nullptr));
		for (int w = 0; w < copies; ++w) list->CopyResource(resB, resA);
		{	// what D3D11 wrote before its signal goes back to D3D11 through D3D12
			auto& p = pay[payload];
			barrier(p.a12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE); barrier(p.b12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyResource(p.b12, p.a12);
			barrier(p.a12, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON); barrier(p.b12, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
		}
		CHECK(list->Close());
		ID3D12CommandList* lists[] = { list }; queue->ExecuteCommandLists(1, lists);
		allocValue[i] = signalValue;
		return true;
	};
	auto work11 = [&](int n) { for (int w = 0; w < n; ++w) ctx->CopyResource(texB, texA); };
	auto stamp11 = [&](int k, UINT64 f) {
		const float c[4] = { float(f & 255) / 255.0f, float((f >> 8) & 255) / 255.0f, float((f >> 16) & 255) / 255.0f, k ? 1.0f : 0.0f };
		ctx->ClearRenderTargetView(pay[k].rtv, c);
	};
	UINT64 payloadChecks = 0, payloadErrors = 0; double gateSum = 0, gateMax = 0;

	const double start = NowMs(); double nextProgress = start + 5000; UINT64 frame = 0; bool ok = true;
	while (ok && NowMs() - start < seconds * 1000.0) {
		const UINT64 per = swap12 ? 3 : 2;                                    // fence values per frame (the D3D12 presenter adds one hand-off)
		const UINT64 a = per * frame + 1, b = a + 1, c = a + 2;
		// Part 1: scene -> D3D12 (the DLSS evaluate in the mod)
		if (swap12 && present12Gate == 2 && frame > 0) {
			// The mod's form (DX12SwapChain::OrderD3D12PresentBeforeD3D11Wait): flush, then a CPU wait for the
			// previous Present's own fence value before the first D3D11 GPU wait of this frame.
			ctx->Flush();
			const double g0 = NowMs();
			if (!(ok = waitFor([&] { return cmd12->GetCompletedValue() >= a - 1; }, "D3D12 present gate", frame))) break;
			const double gd = NowMs() - g0; gateSum += gd; if (gd > gateMax) gateMax = gd;
		}
		if (swap12 && present12Gate == 1 && frame > 0) {
			// Nothing D3D11 submits from here on may wait for a D3D12 value that is queued BEHIND a window-system
			// call of the D3D12 queue thread (Present, swapchain re-creation): let that thread get past them first.
			static InteropPresentGate::QueueDrain* drain12 = [&] {
				winrt::com_ptr<InteropPresentGate::IVkd3dInteropDevice> i; CHECK(dev12->QueryInterface(__uuidof(InteropPresentGate::IVkd3dInteropDevice), i.put_void()));
				winrt::com_ptr<ID3D12CommandQueue> q; q.copy_from(queue);
				return new InteropPresentGate::QueueDrain(std::move(i), std::move(q)); }();
			ctx->Flush();
			const double g0 = NowMs(); const auto r = drain12->Run(std::chrono::milliseconds(5000)); const double gd = NowMs() - g0;
			if (r != InteropPresentGate::QueueDrain::Result::kDone) { std::printf("[%9.1f ms] D3D12 PRESENT GATE %s frame=%llu after %.0f ms\n", NowMs(), r == InteropPresentGate::QueueDrain::Result::kTimedOut ? "TIMED OUT" : "REFUSED", (unsigned long long)frame, gd); ok = false; break; }
			gateSum += gd; if (gd > gateMax) gateMax = gd;
		}
		if (frame > 0 && !cpuMode) CHECK(ctx->Wait(cmd11, a - 1));              // input reuse wait on the previous frame's last D3D12 use
		work11(work); stamp11(0, frame);
		CHECK(ctx->Signal(in11, a)); ctx->Flush(); tSigA[frame & kMask] = NowMs();
		if (!skipWait12) CHECK(queue->Wait(in12, a));
		if (!(ok = exec12(a, frame, work, 0))) break;
		CHECK(queue->Signal(cmd12, a));
		// Part 2: UI -> D3D12 composite -> back to D3D11
		work11(gap); stamp11(1, frame);
		CHECK(ctx->Signal(in11, b)); ctx->Flush(); tSigB[frame & kMask] = NowMs();
		if (!skipWait12) CHECK(queue->Wait(in12, b));
		if (!(ok = exec12(b, frame, work12b, 1))) break;
		CHECK(queue->Signal(cmd12, b));
		if (cpuMode) {
			if (cmd12->GetCompletedValue() < b) {
				CHECK(cmd12->SetEventOnCompletion(b, cpuEvent));
				const double t0 = NowMs();
				while (WaitForSingleObject(cpuEvent, (DWORD)stallMs) != WAIT_OBJECT_0 || cmd12->GetCompletedValue() < b) {
					if (cmd12->GetCompletedValue() >= b) break;
					report("cpu wait for composite", frame, NowMs() - t0);
					if (NowMs() - t0 > 30000) { ok = false; break; }
				}
				if (NowMs() - t0 >= stallMs) { ++stalls; const double w = NowMs() - t0; sumOver += w; if (w > worstMs) worstMs = w; std::printf("[%9.1f ms] RESOLVED cpu wait frame=%llu after %.0f ms\n", NowMs(), (unsigned long long)frame, w); }
				if (!ok) break;
			}
		} else {
			CHECK(ctx->Wait(cmd11, b));                                          // the "menu composite" GPU wait
		}
		work11(1);
		{	// D3D11 reads back what D3D12 produced; the pixel is looked at eight frames later
			const D3D11_BOX box{ 0, 0, 0, 1, 1, 1 };
			for (auto& p : pay) ctx->CopySubresourceRegion(p.staging[frame % kStaging], 0, 0, 0, 0, p.b11, 0, &box);
		}
		if (swap12) {
			// As DX12SwapChain::Present does without native presentation: D3D11 copies the finished frame into a
			// shared texture and signals; the D3D12 queue waits for that, copies it into its back buffer and presents.
			const UINT slot = swap12->GetCurrentBackBufferIndex();
			if (!(ok = waitFor([&] { return cmd12->GetCompletedValue() >= slotValue[slot]; }, "present slot", frame))) break;
			ctx->CopyResource(pay[2].a11, pay[1].b11);
			CHECK(ctx->Signal(done11, frame + 1));
			CHECK(ctx->Signal(in11, c)); ctx->Flush();
			if (!skipWait12) CHECK(queue->Wait(in12, c));
			{
				const int i = allocIndex; allocIndex = (allocIndex + 1) % ring;
				if (!(ok = waitFor([&] { return cmd12->GetCompletedValue() >= allocValue[i]; }, "allocator reuse", frame))) break;
				CHECK(allocs[i]->Reset()); CHECK(list->Reset(allocs[i], nullptr));
				barrier(pay[2].a12, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE); barrier(back12[slot], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
				D3D12_TEXTURE_COPY_LOCATION dst{}; dst.pResource = back12[slot]; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				D3D12_TEXTURE_COPY_LOCATION src{}; src.pResource = pay[2].a12; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				const D3D12_BOX box{ 0, 0, 0, 64, 64, 1 };
				list->CopyTextureRegion(&dst, (UINT)(frame % (UINT64)(winW - 64)), 0, 0, &src, &box);
				barrier(pay[2].a12, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON); barrier(back12[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
				CHECK(list->Close());
				ID3D12CommandList* lists[] = { list }; queue->ExecuteCommandLists(1, lists);
				allocValue[i] = c;
			}
			const double p0 = NowMs(); CHECK(swap12->Present((UINT)present12, present12Flags)); const double pd = NowMs() - p0;
			CHECK(queue->Signal(cmd12, c)); slotValue[slot] = c;
			if (pd >= stallMs) { ++stalls; sumOver += pd; if (pd > worstMs) worstMs = pd; std::printf("[%9.1f ms] SLOW PRESENT (D3D12) frame=%llu %.0f ms\n", NowMs(), (unsigned long long)frame, pd); }
			MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
		} else if (swap) {
			ID3D11Texture2D* back = nullptr; CHECK(swap->GetBuffer(0, IID_PPV_ARGS(&back)));
			const D3D11_BOX box{ 0, 0, 0, 64, 64, 1 };
			ctx->CopySubresourceRegion(back, 0, (UINT)(frame % (UINT64)(winW - 64)), 0, 0, pay[1].b11, 0, &box); back->Release();
			CHECK(ctx->Signal(done11, frame + 1));
			if (presentGate == 2) {	// the mod's own gate class
				static InteropPresentGate::QueueDrain* drain = [&] {
					winrt::com_ptr<InteropPresentGate::IVkd3dInteropDevice> i; CHECK(dev12->QueryInterface(__uuidof(InteropPresentGate::IVkd3dInteropDevice), i.put_void()));
					winrt::com_ptr<ID3D12CommandQueue> q; q.copy_from(queue);
					return new InteropPresentGate::QueueDrain(std::move(i), std::move(q)); }();
				const double g0 = NowMs(); const auto r = drain->Run(std::chrono::milliseconds(5000)); const double gd = NowMs() - g0;
				if (r != InteropPresentGate::QueueDrain::Result::kDone) { std::printf("[%9.1f ms] PRESENT GATE %s frame=%llu after %.0f ms\n", NowMs(), r == InteropPresentGate::QueueDrain::Result::kTimedOut ? "TIMED OUT" : "REFUSED", (unsigned long long)frame, gd); ok = false; break; }
				gateSum += gd; if (gd > gateMax) gateMax = gd;
			}
			if (presentGate == 1) { if (!(ok = waitFor([&] { return cmd12->GetCompletedValue() >= b; }, "present gate", frame))) break; }
			const double p0 = NowMs(); CHECK(swap->Present((UINT)present, presentFlags)); const double pd = NowMs() - p0;
			if (pd >= stallMs) { ++stalls; sumOver += pd; if (pd > worstMs) worstMs = pd; std::printf("[%9.1f ms] SLOW PRESENT frame=%llu %.0f ms\n", NowMs(), (unsigned long long)frame, pd); }
			MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
		} else {
			CHECK(ctx->Signal(done11, frame + 1)); ctx->Flush();
		}
		if (frame >= 8 && ((frame - 8) & 3) == 0) {
			const UINT64 g = frame - 8;
			for (int k = 0; k < 2; ++k) {
				D3D11_MAPPED_SUBRESOURCE m{};
				CHECK(ctx->Map(pay[k].staging[g % kStaging], 0, D3D11_MAP_READ, 0, &m));
				const auto* px = static_cast<const unsigned char*>(m.pData);
				const unsigned char want[4] = { (unsigned char)(g & 255), (unsigned char)((g >> 8) & 255), (unsigned char)((g >> 16) & 255), (unsigned char)(k ? 255 : 0) };
				++payloadChecks;
				if (std::memcmp(px, want, 4) != 0) {
					if (payloadErrors++ < 10) std::printf("[%9.1f ms] PAYLOAD MISMATCH frame=%llu signal=%c got=%02X%02X%02X%02X want=%02X%02X%02X%02X\n", NowMs(), (unsigned long long)g, k ? 'B' : 'A', px[0], px[1], px[2], px[3], want[0], want[1], want[2], want[3]);
				}
				ctx->Unmap(pay[k].staging[g % kStaging], 0);
			}
		}
		// The game runs a few frames ahead of the GPU; hold the same distance.
		if (frame + 1 > (UINT64)ahead) {
			const UINT64 need = frame + 1 - ahead;
			ok = waitFor([&] { return done11->GetCompletedValue() >= need; }, "frame completion", frame);
		}
		++frame;
		if (paceUs > 0) {
			const double until = NowMs() + (std::rand() % paceUs) / 1000.0;
			while (NowMs() < until) { if (until - NowMs() > 1.5) Sleep(1); else SwitchToThread(); }
		}
		if (NowMs() >= nextProgress) {
			std::printf("[%9.1f ms] progress frames=%llu (%.0f fps) stalls=%llu worst=%.0f ms rewinds=%llu\n", NowMs(), (unsigned long long)frame, frame / ((NowMs() - start) / 1000.0), (unsigned long long)stalls, worstMs, (unsigned long long)rewinds.load());
			nextProgress += 5000;
		}
	}
	// Let the frames in flight finish so the last timestamps are complete.
	if (ok && frame > 0) ok = waitFor([&] { return done11->GetCompletedValue() >= frame; }, "final drain", frame);
	// --present12: the last frame's D3D12 list and Present come after done11; its fence value is 3 * frame.
	// (A removed device reports UINT64_MAX as its completed value: that is not completion.)
	if (ok && swap12 && frame > 0) {
		ok = waitFor([&] { return cmd12->GetCompletedValue() >= 3 * frame; }, "final D3D12 present", frame);
		if (cmd12->GetCompletedValue() == UINT64_MAX) { std::printf("the D3D12 fence reports a removed device at the end\n"); ok = false; }
	}
	Sleep(20);
	stop.store(true); if (kicker.joinable()) kicker.join(); if (watcher.joinable()) watcher.join(); if (observer.joinable()) observer.join();
	if (watch == 2 && frame > 16) {
		struct Step { const char* name; std::vector<double>* from; std::vector<double>* to; };
		const Step steps[] = {
			{ "D3D11 signal A requested -> fence shows A   (D3D11 work + Proton notices the D3D11 signal)", &tSigA, &tInA },
			{ "fence shows A -> D3D12 fence shows A done   (D3D12 woken + its work + Proton notices)", &tInA, &tCmdA },
			{ "D3D11 signal B requested -> fence shows B", &tSigB, &tInB },
			{ "fence shows B (and A done) -> D3D12 shows B done", nullptr, &tCmdB },
			{ "D3D12 shows B done -> D3D11 frame finished  (D3D11 GPU wait released + its work)", &tCmdB, &tDone },
		};
		const UINT64 first = frame > kRing ? frame - kRing + 8 : 8, last = frame - 4;
		for (const auto& st : steps) {
			std::vector<double> d; d.reserve(size_t(last - first));
			UINT64 near10 = 0, over20 = 0;
			for (UINT64 f = first; f < last; ++f) {
				const size_t i = size_t(f & kMask);
				const double from = st.from ? (*st.from)[i] : (tInB[i] > tCmdA[i] ? tInB[i] : tCmdA[i]);
				const double v = (*st.to)[i] - from;
				d.push_back(v); if (v > 8.5 && v < 12.5) ++near10; if (v >= 12.5) ++over20;
			}
			std::sort(d.begin(), d.end());
			std::printf("STEP %-90s p50=%7.3f p90=%7.3f p99=%7.3f max=%8.3f ms | ~10ms: %llu (%.1f%%)  >12.5ms: %llu\n", st.name, d[d.size() / 2], d[d.size() * 9 / 10], d[d.size() * 99 / 100], d.back(),
				(unsigned long long)near10, 100.0 * near10 / d.size(), (unsigned long long)over20);
		}
	}
	if ((presentGate == 2 || present12Gate) && frame) std::printf("present gate (queue drain): mean %.3f ms, max %.3f ms per frame\n", gateSum / frame, gateMax);
	const bool relayFailed = (producerRelay && producerRelay->Failed()) || (commandRelay && commandRelay->Failed());
	if (relayMode) {
		const double t0 = NowMs(); producerRelay.reset(); commandRelay.reset(); std::printf("relay teardown after the run: %.0f ms\n", NowMs() - t0);
		// A D3D12 queue wait submitted on the dead fence must not block the queue: wait for a value nobody will
		// ever signal, then check that the queue still gets past it.
		const UINT64 probe = cmd12->GetCompletedValue() + 1;
		CHECK(queue->Wait(in12, 3 * frame + 1000)); CHECK(queue->Signal(cmd12, probe));
		const double t1 = NowMs(); while (cmd12->GetCompletedValue() < probe && NowMs() - t1 < 3000) Sleep(1);
		const bool released = cmd12->GetCompletedValue() >= probe;
		std::printf("queue wait on the stopped pump's fence: %s after %.0f ms\n", released ? "released" : "STILL BLOCKED", NowMs() - t1);
		if (!released) ok = false;
	}
	if (payloadErrors || relayFailed) ok = false;
	if (FAILED(dev11->GetDeviceRemovedReason()) || FAILED(dev12->GetDeviceRemovedReason())) ok = false;   // a lost device is never a pass
	std::printf("RESULT mode=%s frames=%llu seconds=%.1f fps=%.0f stalls=%llu worst=%.0f ms total_stalled=%.0f ms rewinds=%llu payload_checks=%llu payload_errors=%llu relay_failed=%d ok=%d removed11=0x%08lX removed12=0x%08lX\n", mode,
		(unsigned long long)frame, (NowMs() - start) / 1000.0, frame / ((NowMs() - start) / 1000.0), (unsigned long long)stalls, worstMs, sumOver, (unsigned long long)rewinds.load(),
		(unsigned long long)payloadChecks, (unsigned long long)payloadErrors, relayFailed ? 1 : 0, ok ? 1 : 0,
		(unsigned long)dev11->GetDeviceRemovedReason(), (unsigned long)dev12->GetDeviceRemovedReason());
	TerminateProcess(GetCurrentProcess(), ok ? 0 : 3);   // skip teardown: a stuck device must not hang the exit
	return 0;
}
