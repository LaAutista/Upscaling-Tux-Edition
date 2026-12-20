// Standalone hardware regression for the Tux NGX adapter, mask and resolve passes.
// Run from a test directory that contains the optional NVIDIA runtime.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define FRAMEWARP_MATH_ONLY
#include <windows.h>
#include <winrt/base.h>
#include <directx/d3dx12.h>
#include <dxgi1_6.h>
#include <DirectXMath.h>
#include <DirectXPackedVector.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <stdexcept>
#include <vector>
#include <utility>
#include <array>
#include <algorithm>
#include <cstring>
namespace logger
{
template <class... T> void info(std::format_string<T...> s, T&&... t)
{
	std::puts(std::format(s, std::forward<T>(t)...).c_str());
}
template <class... T> void warn(std::format_string<T...> s, T&&... t)
{
	std::puts(std::format(s, std::forward<T>(t)...).c_str());
}
} // namespace logger
#include "FrameWarp.h"
#include "FrameWarpMask.h"
#include "FrameWarpResolve.h"
// Build as a single test translation unit so the adapter uses the console logger above.
#include "nvngx_latewarp_direct.cpp"
namespace fw = FrameWarp;
using winrt::com_ptr;
using Resource = com_ptr<ID3D12Resource>;
#define CHECK(call)                                                                                                    \
	do                                                                                                                 \
	{                                                                                                                  \
		HRESULT hr_ = (call);                                                                                          \
		if (FAILED(hr_)) throw std::runtime_error(std::format("{} returned {:08x}", #call, uint32_t(hr_)));            \
	} while (0)
#define EXPECT(call)                                                                                                   \
	do                                                                                                                 \
	{                                                                                                                  \
		if (!(call)) throw std::runtime_error(std::format("{} failed at {}", #call, __LINE__));                        \
	} while (0)
using Byte = unsigned char;
struct Context
{
	com_ptr<IDXGIFactory4> factory;
	com_ptr<IDXGIAdapter1> adapter;
	com_ptr<ID3D12Device> device;
	com_ptr<ID3D12CommandQueue> queue;
	com_ptr<ID3D12CommandAllocator> alloc;
	com_ptr<ID3D12GraphicsCommandList> list;
	com_ptr<ID3D12Fence> fence;
	uint64_t count = 0;
	std::vector<Resource> uploads;
	nvngx::latewarp::D3D12Backend backend;
	fw::Resolve<false> edges;
	fw::Resolve<true> guides;
	FrameWarpMask::Pass maskPass;
	bool ngx = false;
	Context()
	{
		CHECK(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())));
		DXGI_ADAPTER_DESC1 desc{};
		for (unsigned i = 0;; ++i)
		{
			adapter = nullptr;
			CHECK(factory->EnumAdapters1(i, adapter.put()));
			CHECK(adapter->GetDesc1(&desc));
			if (desc.VendorId == 0x10de) break;
		}
		printf("NV adapter %04X\n", desc.DeviceId);
		CHECK(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device.put())));
		const D3D12_COMMAND_QUEUE_DESC q{};
		CHECK(device->CreateCommandQueue(&q, IID_PPV_ARGS(queue.put())));
		CHECK(device->CreateCommandAllocator(q.Type, IID_PPV_ARGS(alloc.put())));
		CHECK(device->CreateCommandList(0, q.Type, alloc.get(), nullptr, IID_PPV_ARGS(list.put())));
		CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())));
		wchar_t dir[1024]{};
		DWORD len = GetCurrentDirectoryW(1024, dir);
		EXPECT(len && len < 1000);
		const std::wstring logs = std::wstring(dir) + L"\\ngx_logs";
		EXPECT(CreateDirectoryW(logs.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS);
		const wchar_t* paths[] = {dir};
		NVSDK_NGX_FeatureCommonInfo common{};
		common.PathListInfo.Path = paths;
		common.PathListInfo.Length = 1;
		// NGX sample application ID, as in the Reflex 2 Warp Lab.
		auto result = NVSDK_NGX_D3D12_Init(231313132ull, logs.c_str(), device.get(), &common, NVSDK_NGX_Version_API);
		printf("NGX init result %08X\n", unsigned(result));
		EXPECT(NVSDK_NGX_SUCCEED(result));
		ngx = true;
	}
	~Context()
	{
		backend.ReleaseAll();
		if (ngx) NVSDK_NGX_D3D12_Shutdown1(device.get());
	}
	void submit()
	{
		CHECK(list->Close());
		ID3D12CommandList* lists[] = {list.get()};
		queue->ExecuteCommandLists(1, lists);
		CHECK(queue->Signal(fence.get(), ++count));
		winrt::handle done(CreateEventW(nullptr, FALSE, FALSE, nullptr));
		EXPECT(done);
		CHECK(fence->SetEventOnCompletion(count, done.get()));
		EXPECT(WaitForSingleObject(done.get(), 15000) == WAIT_OBJECT_0);
		CHECK(device->GetDeviceRemovedReason());
		uploads.clear();
		CHECK(alloc->Reset());
		CHECK(list->Reset(alloc.get(), nullptr));
	}
	Resource resource(const D3D12_RESOURCE_DESC& d, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
	{
		Resource r;
		const auto h = CD3DX12_HEAP_PROPERTIES(type);
		CHECK(device->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(r.put())));
		return r;
	}
	Resource upload(uint64_t n)
	{
		return resource(CD3DX12_RESOURCE_DESC::Buffer(n), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	}
	void transition(const Resource& r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
	{
		auto b = CD3DX12_RESOURCE_BARRIER::Transition(r.get(), before, after);
		list->ResourceBarrier(1, &b);
	}
	Resource image(UINT w, UINT h, DXGI_FORMAT fmt, const void* src = nullptr)
	{
		const auto d = CD3DX12_RESOURCE_DESC::Tex2D(
			fmt, w, h, 1, 1, 1, 0, src ? D3D12_RESOURCE_FLAG_NONE : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		auto tex = resource(d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
		if (src)
		{
			UINT64 bytes, total;
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
			device->GetCopyableFootprints(&d, 0, 1, 0, &footprint, nullptr, &bytes, &total);
			auto staging = upload(total);
			Byte* p;
			const D3D12_RANGE empty{};
			CHECK(staging->Map(0, &empty, (void**)&p));
			for (UINT y = 0; y < h; ++y)
				memcpy(p + footprint.Footprint.RowPitch * y, (const Byte*)src + bytes * y, bytes);
			staging->Unmap(0, nullptr);
			auto from = CD3DX12_TEXTURE_COPY_LOCATION(staging.get(), footprint);
			auto to = CD3DX12_TEXTURE_COPY_LOCATION(tex.get(), 0);
			transition(tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
			transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
			uploads.push_back(staging);
		}
		return tex;
	}
	struct Readback
	{
		Resource staging;
		UINT pitch, w, h;
		UINT64 row;
		template <class T> std::vector<T> data() const
		{
			EXPECT(sizeof(T) * w == row);
			std::vector<T> v(w * h);
			Byte* src;
			CHECK(staging->Map(0, nullptr, (void**)&src));
			for (UINT y = 0; y < h; ++y) memcpy(v.data() + y * w, src + y * pitch, row);
			const D3D12_RANGE empty{};
			staging->Unmap(0, &empty);
			return v;
		}
	};
	Readback read(const Resource& r)
	{
		const auto d = r->GetDesc();
		UINT64 bytes, total;
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		device->GetCopyableFootprints(&d, 0, 1, 0, &footprint, nullptr, &bytes, &total);
		auto staging =
			resource(CD3DX12_RESOURCE_DESC::Buffer(total), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
		auto to = CD3DX12_TEXTURE_COPY_LOCATION(staging.get(), footprint);
		auto from = CD3DX12_TEXTURE_COPY_LOCATION(r.get(), 0);
		transition(r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
		transition(r, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		return {staging, footprint.Footprint.RowPitch, UINT(d.Width), d.Height, bytes};
	}
};

struct Pair
{
	float m[32];
	fw::Projection map;
	Pair(UINT w, UINT h, double yaw, double pitch, bool orbit, bool mask = true, double sx = .64)
	{
		// Synthetic Fallout perspective. Rotate about the eye or a third-person pivot.
		using namespace DirectX;
		double e = .26, c = cos(e), s = sin(e), sy = sx * w / h;
		const fw::Mat3 camera = {{{0, -sx, 0}, {-s * sy, 0, c * sy}, {c, 0, s}}};
		fw::Mat3 h3, turn;
		EXPECT(fw::FitTurn(camera, yaw, pitch, h3, turn));
		const XMMATRIX view(XMVectorSet(0, float(-s), float(c), 0), XMVectorSet(-1, 0, 0, 0),
							XMVectorSet(0, float(c), float(s), 0), XMVectorSet(0, 0, 0, 1));
		const XMMATRIX vp = view * XMMatrixPerspectiveFovLH(float(2 * atan(1 / sy)), float(w) / h, 10.f, 50000.f);
		XMFLOAT4X4 r;
		XMStoreFloat4x4(&r, XMMatrixIdentity());
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j) r.m[i][j] = float(turn.m[j][i]);
		const auto eye = orbit ? XMVectorSet(129, 29, 34, 1) : XMVectorSet(0, 0, 0, 1);
		const XMMATRIX M = XMMatrixInverse(nullptr, vp) * XMMatrixTranslationFromVector(XMVectorNegate(eye)) *
						   XMLoadFloat4x4(&r) * XMMatrixTranslationFromVector(eye) * vp;
		XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(m), M);
		XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(m + 16), XMMatrixInverse(nullptr, M));
		EXPECT(fw::MakeProjection(m, w, h, orbit, mask ? 0.1f : 0.f, map));
	}
};

struct UV
{
	double u, v;
};
UV project(double u, double v, double z, const float* m)
{
	auto axis = [&](int i) { return (u * 2 - 1) * m[i] + (1 - v * 2) * m[4 + i] + z * m[8 + i] + m[12 + i]; };
	return {.5 + .5 * axis(0) / axis(3), .5 - .5 * axis(1) / axis(3)};
}
double fit(double u, const fw::Border& b, int axis, bool inverse = false)
{
	int side = axis + (u > .5 ? 2 : 0);
	double width = b.width[side];
	double r = width - (u > .5 ? 1 - u : u);
	if (r <= 0.) return u;
	double out = width - r / (1. + (inverse ? -1. : 1.) * b.curvature[side] * r);
	return u > .5 ? 1 - out : out;
}
UV compress(UV q, const fw::Border& b)
{
	return {fit(q.u, b, 0), fit(q.v, b, 1)};
}
bool weapon(double u, double v)
{
	return (u > .545 && u < .613 && v > .575) || (u > .88 && u < .963 && v > .75);
}
struct Pixel
{
	Byte r, g, b, a;
};
using Half2 = DirectX::PackedVector::XMHALF2;
struct Run
{
	Context& ctx;
	UINT w, h, tw, th;
	std::vector<Pixel> pattern;
	std::vector<float> ds;
	bool masked;
	Resource scene, flat, depth, motion, warped, mask, full, dz, dm;
	Run(Context& g, UINT W, UINT H, UINT TW, UINT TH, bool nearest)
		: ctx(g), w(W), h(H), tw(TW), th(TH), pattern(w * h), ds(tw * th), masked(nearest)
	{
		for (UINT y = 0; y < th; y++)
			for (UINT x = 0; x < tw; x++)
			{
				double u = (x + .5) / tw, v = (y + .5) / th;
				ds[y * tw + x] = masked && weapon(u, v) ? .01f : .998f;
			}
		for (UINT y = 0; y < h; y++)
			for (UINT x = 0; x < w; x++)
			{
				double u = (x + .5) / w, v = (y + .5) / h;
				auto& p = pattern[y * w + x];
				p = {Byte(8 + 240 * u), Byte(8 + 240 * v), Byte(((x / 13) ^ (y / 11)) % 2 ? 170 : 54), 255};
				if (ds[UINT(v * th) * tw + UINT(u * tw)] < .1f) p = {255, 0, 255, 255};
			}
		scene = ctx.image(w, h, DXGI_FORMAT_R8G8B8A8_UNORM, pattern.data());
		flat = ctx.image(w, h, DXGI_FORMAT_R16_UNORM, std::vector<uint16_t>(w * h, 32768).data());
		depth = ctx.image(tw, th, DXGI_FORMAT_R32_FLOAT, ds.data());
		motion = ctx.image(tw, th, DXGI_FORMAT_R16G16_FLOAT, std::vector<uint32_t>(tw * th, 0).data());
		warped = ctx.image(w, h, DXGI_FORMAT_R8G8B8A8_UNORM);
		dz = ctx.image(tw, th, DXGI_FORMAT_R32_FLOAT);
		dm = ctx.image(tw, th, DXGI_FORMAT_R16G16_FLOAT);
		if (masked)
			EXPECT(FrameWarpMask::Record(ctx.device.get(), ctx.list.get(), ctx.maskPass, mask, full, depth.get(), w, h,
										 .1f, 0, 3));
		ctx.submit();
	}
	void timing(const Pair& pair)
	{
		UINT64 frequency{};
		CHECK(ctx.queue->GetTimestampFrequency(&frequency));
		EXPECT(frequency > 0);
		com_ptr<ID3D12QueryHeap> queries;
		D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 4, 0};
		CHECK(ctx.device->CreateQueryHeap(&desc, IID_PPV_ARGS(queries.put())));
		auto ticks = ctx.resource(CD3DX12_RESOURCE_DESC::Buffer(4 * sizeof(UINT64)), D3D12_HEAP_TYPE_READBACK,
								  D3D12_RESOURCE_STATE_COPY_DEST);
		auto matrices = ctx.upload(128);
		void* p{};
		CHECK(matrices->Map(0, nullptr, &p));
		memcpy(p, pair.m, 128);
		matrices->Unmap(0, nullptr);
		nvngx::latewarp::D3D12Parameters param{};
		param.hudlessColor = scene.get();
		param.depth = flat.get();
		param.noWarpMask = mask.get();
		param.output = warped.get();
		param.matrixBuffer = matrices.get();
		param.width = param.depthWidth = w;
		param.height = param.depthHeight = h;
		auto stamp = [&](UINT i) { ctx.list->EndQuery(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, i); };
		std::array<std::vector<double>, 4> series;
		for (int i = 0; i < 25; ++i)
		{
			stamp(0);
			EXPECT(ctx.backend.Evaluate(ctx.list.get(), param));
			stamp(1);
			EXPECT(ctx.edges.Record(ctx.device.get(), ctx.list.get(), i % 3, 3, pair.map, {}, full.get(), scene.get(),
									warped.get()));
			stamp(2);
			EXPECT(ctx.guides.Record(ctx.device.get(), ctx.list.get(), i % 3, 3, pair.map, pair.map, depth.get(),
									 motion.get(), dz.get(), dm.get()));
			stamp(3);
			ctx.list->ResolveQueryData(queries.get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 4, ticks.get(), 0);
			ctx.submit();
			UINT64* t{};
			CHECK(ticks->Map(0, nullptr, (void**)&t));
			EXPECT(t[3] >= t[2] && t[2] >= t[1] && t[1] >= t[0]);
			if (i >= 5)
			{
				for (unsigned j = 0; j < 3; ++j) series[j].push_back(1e3 * double(t[j + 1] - t[j]) / frequency);
				series[3].push_back(1e3 * double(t[3] - t[1]) / frequency);
			}
			const D3D12_RANGE empty{};
			ticks->Unmap(0, &empty);
		}
		const char* labels[] = {"NVIDIA", "Edge", "Guide", "Edge+Guide"};
		for (size_t j = 0; j < series.size(); ++j)
		{
			auto& v = series[j];
			std::sort(v.begin(), v.end());
			printf("timing %s n=%zu median_ms=%.5f p95_ms=%.5f min_ms=%.5f max_ms=%.5f\n", labels[j], v.size(),
				   .5 * (v[9] + v[10]), v[18], v.front(), v.back());
		}
	}
	void check(Pair& pair, const char* label, bool testGuides = true)
	{
		const auto& map = pair.map;
		auto matrices = ctx.upload(128);
		void* p;
		CHECK(matrices->Map(0, nullptr, &p));
		memcpy(p, pair.m, 128);
		matrices->Unmap(0, nullptr);
		nvngx::latewarp::D3D12Parameters params{};
		params.hudlessColor = scene.get();
		params.depth = map.orbit ? depth.get() : flat.get();
		params.noWarpMask = mask.get();
		params.output = warped.get();
		params.matrixBuffer = matrices.get();
		params.width = params.depthWidth = w;
		params.height = params.depthHeight = h;
		EXPECT(ctx.backend.Evaluate(ctx.list.get(), params));
		auto before = ctx.read(warped);
		EXPECT(ctx.edges.Record(ctx.device.get(), ctx.list.get(), 1, 3, map, {}, masked ? full.get() : params.depth,
								scene.get(), warped.get()));
		auto after = ctx.read(warped);
		if (testGuides)
			EXPECT(ctx.guides.Record(ctx.device.get(), ctx.list.get(), 0, 3, map, {}, depth.get(), motion.get(),
									 dz.get(), dm.get()));
		auto aligned = ctx.read(dm);
		auto depths = ctx.read(dz);
		ctx.submit();
		auto raw = before.data<Pixel>(), out = after.data<Pixel>();
		auto mv = aligned.data<Half2>();
		auto z = depths.data<float>();
		unsigned holes = 0, fallback = 0, leaks = 0, fixed = 0, moved = 0, center = 0, changes = 0, mismatch = 0,
				 ghost = 0, errRaw = 0, fromWeapon = 0, fromStill = 0, contourErrors = 0;
		double maxErr = 0, avgErr = 0;
		unsigned centreError = 0;
		// The raw runtime is the baseline. Independent CPU reference checks
		// UV coordinates using R and G. B carries a high-frequency checker.
		for (UINT y = 0; y < h; ++y)
			for (UINT x = 0; x < w; ++x)
			{
				UINT i = y * w + x;
				double u = (x + .5) / w, v = (y + .5) / h;
				auto old = raw[i], now = out[i], original = pattern[i];
				auto q = project(u, v, map.orbit ? 1. : .5, pair.m);
				auto target = compress(q, map.border);
				if (map.orbit) target = compress(project(u, v, .998, pair.m), map.border);
				if (original.b == 255)
				{
					++fixed;
					moved += memcmp(&now, &original, 4) != 0;
					continue;
				}
				if (now.b == 255) ++ghost;
				bool outer = std::min({q.u - map.border.width[0], q.v - map.border.width[1],
									   1 - q.u - map.border.width[2], 1 - q.v - map.border.width[3], u - .018,
									   1 - u - .018, v - .018 * w / h, 1 - v - .018 * w / h}) < 1e-5;
				if (!outer)
				{
					++center;
					changes += memcmp(&now, &old, 4) != 0;
				}
				bool hole = std::min({q.u, 1 - q.u, q.v, 1 - q.v}) < 0;
				// The Tux mask itself lives at display resolution. Sample that exact mask.
				bool projectedWeapon = masked && pattern[std::clamp(int(target.v * h), 0, int(h) - 1) * w +
														 std::clamp(int(target.u * w), 0, int(w) - 1)]
														 .b == 255;
				if (projectedWeapon)
				{
					if (hole)
					{
						++fromWeapon;
						fromStill += memcmp(&now, &original, 4) == 0;
						double lo = 0., hi = 1.;
						for (int j = 0; j < 7; ++j)
						{
							double t = .5 * (lo + hi);
							int px = std::clamp(int((u + t * (target.u - u)) * w), 0, int(w) - 1);
							int py = std::clamp(int((v + t * (target.v - v)) * h), 0, int(h) - 1);
							if (pattern[py * w + px].b == 255)
								hi = t;
							else
								lo = t;
						}
						double ru = 7.5 + 240 * (u + lo * (target.u - u)), rv = 7.5 + 240 * (v + lo * (target.v - v));
						if (std::abs(ru - now.r) > 2 || std::abs(rv - now.g) > 2) ++contourErrors;
					}
					continue;
				}
				double err = std::max(std::abs(now.r - (7.5 + 240 * std::clamp(target.u, 0., 1.))),
									  std::abs(now.g - (7.5 + 240 * std::clamp(target.v, 0., 1.))));
				if (hole && std::max(std::abs(target.u - u), std::abs(target.v - v)) > .02)
				{
					++holes;
					fallback += memcmp(&old, &original, 4) == 0;
					leaks += memcmp(&now, &original, 4) == 0;
					errRaw += std::max(std::abs(old.r - (7.5 + 240 * target.u)),
									   std::abs(old.g - (7.5 + 240 * target.v))) > 2;
				}
				if (!outer && !masked && !map.orbit && err > 2.) ++centreError;
				if (outer && !masked)
				{
					maxErr = std::max(maxErr, err);
					avgErr += err;
					if (err > 2.) ++mismatch;
				}
			}
		printf("%s %ux%u holes=%u raw_stale=%u raw_err=%u resolved_stale=%u centre=%u centre_changes=%u weapon=%u "
			   "weapon_changes=%u ghost=%u edge_mismatch=%u max_rg=%.4f mean=%.4f\n",
			   label, w, h, holes, fallback, errRaw, leaks, center, changes, fixed, moved, ghost, mismatch, maxErr,
			   avgErr / std::max(1u, w * h - center));
		printf("hole rays behind weapon=%u identical_codes=%u contour_errors=%u incorrect_centre=%u\n", fromWeapon,
			   fromStill, contourErrors, centreError);
		EXPECT(center && !changes && !leaks && !moved && !mismatch && !ghost && !contourErrors && !centreError);
		if (masked) EXPECT(fixed && fromWeapon && fromStill < fromWeapon / 4);
		if (holes) EXPECT(errRaw > holes / 2);
		if (testGuides) checkGuides(map, mv, z);
	}
	void checkReversal(const Pair& first, const Pair& next)
	{
		using namespace DirectX::PackedVector;
		// Camera reverses direction. The right half of the scene moves independently.
		const auto& prev = first.map;
		const auto& cur = next.map;
		std::vector<Half2> src(tw * th);
		for (UINT y = 0; y < th; ++y)
			for (UINT x = 0; x < tw; ++x) src[y * tw + x] = Half2(x < tw / 2 ? -.03125f : .0625f, .015625f);
		auto moving = ctx.image(tw, th, DXGI_FORMAT_R16G16_FLOAT, src.data());
		EXPECT(ctx.guides.Record(ctx.device.get(), ctx.list.get(), 0, 3, cur, prev, depth.get(), moving.get(), dz.get(),
								 dm.get()));
		auto resolved = ctx.read(dm);
		auto unchanged = ctx.read(moving);
		ctx.submit();
		auto result = resolved.data<Half2>();
		auto original = unchanged.data<Half2>();
		EXPECT(memcmp(src.data(), original.data(), src.size() * sizeof(Half2)) == 0);
		double peak = 0.;
		for (UINT y = 0; y < th; ++y)
			for (UINT x = 0; x < tw; ++x)
			{
				const double u = (x + .5) / tw, v = (y + .5) / th;
				auto q = compress(project(u, v, .5, cur.toRender.data()), cur.border);
				const auto vel =
					src[std::clamp(int(q.v * th), 0, int(th) - 1) * tw + std::clamp(int(q.u * tw), 0, int(tw) - 1)];
				auto undo = [&](double t, int axis) {
					const double inside = std::clamp(t, 0., 1.);
					return fit(inside, prev.border, axis, true) + t - inside;
				};
				auto target = project(undo(q.u + XMConvertHalfToFloat(vel.x), 0),
									  undo(q.v + XMConvertHalfToFloat(vel.y), 1), .998, prev.toDisplay.data());
				const auto seen = result[y * tw + x];
				double error = std::max(std::abs(XMConvertHalfToFloat(seen.x) + u - target.u) * tw,
										std::abs(XMConvertHalfToFloat(seen.y) + v - target.v) * th);
				EXPECT(std::isfinite(error));
				peak = std::max(peak, error);
			}
		printf("Reversal with two velocities, peak error %.5f pixels. Source motion unchanged.\n", peak);
		EXPECT(peak < .4);
	}
	void checkGuides(const fw::Projection& map, const std::vector<Half2>& mv, const std::vector<float>& z)
	{
		using namespace DirectX::PackedVector;
		auto sample = [&](UV q) {
			return ds[UINT(std::clamp(int(q.v * th), 0, int(th) - 1)) * tw +
					  UINT(std::clamp(int(q.u * tw), 0, int(tw) - 1))];
		};
		unsigned bad = 0, stationary = 0, valid = 0, wrongDepth = 0;
		double maxE = 0;
		for (UINT y = 0; y < th; y++)
			for (UINT x = 0; x < tw; x++)
			{
				UINT i = y * tw + x;
				double u = (x + .5) / tw, v = (y + .5) / th;
				auto target = compress(project(u, v, .5, map.toRender.data()), map.border);
				const bool skip = ds[i] < map.nearest || sample(target) < map.nearest;
				if (skip) target = {u, v};
				const double error = std::max(std::abs(XMConvertHalfToFloat(mv[i].x) + u - target.u) * tw,
											  std::abs(XMConvertHalfToFloat(mv[i].y) + v - target.v) * th);
				if (!std::isfinite(error) || error > .3) ++bad;
				maxE = std::max(error, maxE);
				if (std::abs(z[i] - ds[i]) > .001 || !std::isfinite(z[i])) ++wrongDepth;
				++valid;
			}
		EXPECT(ctx.guides.Record(ctx.device.get(), ctx.list.get(), 1, 3, map, map, depth.get(), motion.get(), dz.get(),
								 dm.get()));
		auto same = ctx.read(dm);
		fw::Projection still;
		still.nearest = map.nearest;
		EXPECT(ctx.guides.Record(ctx.device.get(), ctx.list.get(), 2, 3, still, map, depth.get(), motion.get(),
								 dz.get(), dm.get()));
		auto stopped = ctx.read(dm);
		ctx.submit();
		auto rest = same.data<Half2>(), returning = stopped.data<Half2>();
		unsigned missed = 0;
		double stopMax = 0;
		for (UINT y = 0; y < th; ++y)
			for (UINT x = 0; x < tw; ++x)
			{
				UINT i = y * tw + x;
				double u = (x + .5) / tw, v = (y + .5) / th;
				if (std::hypot(XMConvertHalfToFloat(rest[i].x) * tw, XMConvertHalfToFloat(rest[i].y) * th) > .1)
					++stationary;
				auto target =
					project(fit(u, map.border, 0, true), fit(v, map.border, 1, true), ds[i], map.toDisplay.data());
				if (ds[i] < map.nearest) target = {u, v};
				const double error = std::max(std::abs(XMConvertHalfToFloat(returning[i].x) + u - target.u) * tw,
											  std::abs(XMConvertHalfToFloat(returning[i].y) + v - target.v) * th);
				if (error > .65 || !std::isfinite(error)) ++missed;
				stopMax = std::max(error, stopMax);
			}
		printf("guides=%ux%u samples=%u bad=%u max_err_px=%.5f wrong_depth=%u same_residuals=%u stop_errors=%u "
			   "stop_max_px=%.5f\n",
			   tw, th, valid, bad, maxE, wrongDepth, stationary, missed, stopMax);
		EXPECT(bad <= 2 && !stationary && !wrongDepth && !missed);
	}
};

int main(int argc, char** argv)
try
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	for (bool guides : {false, true})
	{
		com_ptr<ID3DBlob> blob, diag;
		D3D_SHADER_MACRO defines[] = {{"GUIDES", "1"}, {nullptr, nullptr}};
		auto hr = D3DCompile(fw::shader, sizeof(fw::shader) - 1, nullptr, guides ? defines : nullptr, nullptr, "main",
							 "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.put(), diag.put());
		if (diag) puts((const char*)diag->GetBufferPointer());
		CHECK(hr);
		printf("Validated %s shader DXBC %zu bytes\n", guides ? "guide" : "edge", blob->GetBufferSize());
	}
	if (argc > 1 && strcmp(argv[1], "compile") == 0) return 0;
	Context g;
	if (argc > 1 && strcmp(argv[1], "timing") == 0)
	{
		Run run(g, 2560, 1600, 1706, 1066, true);
		Pair turn(run.w, run.h, -.12, .0027, false, true);
		run.timing(turn);
	}
	else if (argc > 1 && strcmp(argv[1], "full") == 0)
	{
		Run run(g, 2560, 1600, 1706, 1066, true);
		Pair turn(run.w, run.h, -.12, .0027, false, true);
		run.check(turn, "DLSS-quality geometry");
	}
	else
	{
		{
			Run run(g, 800, 500, 533, 333, false);
			Pair left(run.w, run.h, -.12, 0, false, false);
			Pair right(run.w, run.h, .12, -.043, false, false);
			Pair slight(run.w, run.h, .006, .003, false, false);
			Pair identity(run.w, run.h, 0, 0, false, false);
			Pair zoom(run.w, run.h, -.12, .12, false, false, 8.);
			run.check(left, "left");
			run.check(right, "right");
			run.check(slight, "small");
			run.check(identity, "identity");
			run.check(zoom, "scope");
			run.checkReversal(left, right);
		}
		{
			Run run(g, 800, 500, 533, 333, true);
			Pair turn(run.w, run.h, -.12, .0027, false, true);
			run.check(turn, "weapon");
		}
		{
			Run run(g, 800, 500, 800, 500, false);
			Pair orbit(run.w, run.h, .08, -.035, true, false);
			run.check(orbit, "orbit", false);
		}
	}
	puts("PASS");
	return 0;
}
catch (const std::exception& e)
{
	printf("FAILED %s\n", e.what());
	return 2;
}
