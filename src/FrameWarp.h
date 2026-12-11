#pragma once

/*
 * Frame warp (late reprojection): the late mouse reading and the camera turn. The warp itself is done by NVIDIA's
 * Reflex 2 Frame Warp runtime, nvngx_latewarp.dll (nvngx_latewarp_direct.h; the file is not part of this
 * repository). Without it nothing is warped.
 *
 * What it does: before the HUD is drawn over the finished world image, the image is turned by the mouse movement
 * that arrived after the game sampled input for that frame. The HUD stays unwarped. Rotation only.
 *
 * Where the numbers come from (Fallout 4 1.11.240, read in the disassembly):
 *  - BSPCMouseDevice adds raw mouse movement (WM_INPUT) to two counters at +0x74 / +0x78; its Poll (vtable slot 1)
 *    hands them to the game once per frame and zeroes them. The counters at Present time are therefore exactly the
 *    movement the NEXT frame will use. Present runs on the window thread, so pending WM_INPUT is dispatched to the
 *    game's own window procedure first.
 *  - Radians per mouse count are not computed from game settings but measured: counts Poll consumed for a frame
 *    against the turn of that frame's camera. That follows sensitivity, aiming and mods, and it tells when the
 *    mouse does not drive the camera (menus, scripted scenes): then nothing is warped.
 *
 * Settings, Upscaling.ini:
 *   [FrameWarp]
 *   bFrameWarp = 0   ; 1 = on. Needs an upscaler mode (the world image must be separate from the HUD), no frame generation.
 *   bFrameWarpLog = 0   ; 1 = a summary line every 600 frames
 *
 * Limits: the first-person weapon is part of the world image and turns with it; camera movement (walking) is not
 * warped; mouse acceleration makes the measured factor approximate.
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <utility>

namespace FrameWarp
{
	struct Mat3
	{
		double m[3][3];
	};

	inline Mat3 Mul(const Mat3& a, const Mat3& b)
	{
		Mat3 r{};
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				for (int k = 0; k < 3; ++k) r.m[i][j] += a.m[i][k] * b.m[k][j];
		return r;
	}

	inline bool Invert(const Mat3& a, Mat3& out)
	{
		const auto& m = a.m;
		const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
		                   m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
		if (!std::isfinite(det) || std::abs(det) < 1e-12) return false;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j) {
				const int a0 = (j + 1) % 3, a1 = (j + 2) % 3, b0 = (i + 1) % 3, b1 = (i + 2) % 3;
				out.m[i][j] = (m[a0][b0] * m[a1][b1] - m[a0][b1] * m[a1][b0]) / det;
			}
		return true;
	}

	/// Rotation by angle around a unit axis (column vectors).
	inline Mat3 Rotation(double x, double y, double z, double angle)
	{
		const double c = std::cos(angle), s = std::sin(angle), t = 1.0 - c;
		return { { { t * x * x + c, t * x * y - s * z, t * x * z + s * y },
			{ t * x * y + s * z, t * y * y + c, t * y * z - s * x },
			{ t * x * z - s * y, t * y * z + s * x, t * z * z + c } } };
	}

	/// The warp for a camera whose world direction -> clip (x, y, w) matrix is `clip`, turned by `yaw` around world
	/// up and `pitch` towards it. Result maps an output pixel's (ndc.x, ndc.y, 1) to the rendered image's clip
	/// (x, y, w). False: no usable camera (looking straight up/down, broken matrix).
	inline bool Homography(const Mat3& clip, double yaw, double pitch, Mat3& out, double* heading = nullptr, double* elevation = nullptr, Mat3* turnOut = nullptr)
	{
		Mat3 inverse{};
		if (!Invert(clip, inverse)) return false;
		// Forward = the world direction that lands on the screen centre.
		double f[3] = { inverse.m[0][2], inverse.m[1][2], inverse.m[2][2] };
		const double length = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
		if (!(length > 1e-9)) return false;
		for (auto& v : f) v /= length;
		const double flat = std::sqrt(f[0] * f[0] + f[1] * f[1]);
		if (!(flat > 0.05)) return false;
		if (heading) *heading = std::atan2(f[1], f[0]);
		if (elevation) *elevation = std::asin(std::clamp(f[2], -1.0, 1.0));
		// forward x up: turning around it by a positive angle raises the view.
		const auto turn = Mul(Rotation(0, 0, 1, yaw), Rotation(f[1] / flat, -f[0] / flat, 0, pitch));
		if (turnOut) *turnOut = turn;
		out = Mul(Mul(clip, turn), inverse);
		return std::isfinite(out.m[2][2]) && std::abs(out.m[2][2]) > 1e-9;
	}

	/// Radians per mouse count for one axis, measured. 0 = not known.
	struct Gain
	{
		double value = 0.0;
		int rejected = 0;
		bool agreed = false;  ///< the last frame with real mouse movement matched the factor

		void Learn(double turned, int counts)
		{
			if (std::abs(counts) < 8) return;
			const double sample = turned / counts;
			const bool plausible = std::isfinite(sample) && std::abs(sample) > 1e-6 && std::abs(sample) < 0.02;
			const bool matches = plausible && (value == 0.0 || (sample * value > 0 && std::abs(sample) > 0.5 * std::abs(value) && std::abs(sample) < 2.0 * std::abs(value)));
			agreed = matches;
			if (matches) {
				value = value == 0.0 ? sample : value + 0.2 * (sample - value);
				rejected = 0;
			} else if (++rejected >= 8) {
				value = 0.0;
				rejected = 0;
			}
		}
	};

#ifndef FRAMEWARP_MATH_ONLY
}
#include <SimpleIni.h>
#include "Util.h"
namespace FrameWarp
{
	struct MousePoll
	{
		static void thunk(RE::BSInputDevice* a_device, float a_time)
		{
			const auto* raw = reinterpret_cast<const std::byte*>(a_device);
			int32_t x, y;
			std::memcpy(&x, raw + 0x74, 4);
			std::memcpy(&y, raw + 0x78, 4);
			// The first thread to poll owns the accumulator; a poll from any other thread is not counted.
			DWORD owner = 0;
			const auto current = GetCurrentThreadId();
			if (thread.compare_exchange_strong(owner, current, std::memory_order_relaxed) || owner == current) {
				consumedX.fetch_add(x, std::memory_order_relaxed);
				consumedY.fetch_add(y, std::memory_order_relaxed);
			}
			func(a_device, a_time);
		}
		static inline REL::Relocation<decltype(thunk)> func;
		// Written by the polling thread (the game's main thread), taken by Compute on the window thread.
		static inline std::atomic<int> consumedX{ 0 }, consumedY{ 0 };
		static inline std::atomic<DWORD> thread{ 0 };
	};

	inline constexpr char kIniPath[] = "Data\\MCM\\Settings\\Upscaling.ini";

	struct State
	{
		bool enabled = false, log = false, installed = false, hooked = false, unsupported = false;
		bool loaded = false;  ///< the ini was read: from then on Upscaling::SaveSettings writes bFrameWarp back
		std::uint32_t frameSerial = 1;  ///< counts Presents while on; a depth capture belongs to the frame with its serial
		float maskDepth = 0;  ///< [FrameWarp] fFrameWarpMaskDepth: device depth below which a pixel is arms or weapon and is not warped; 0 = no mask
		double testTurn = 0;  ///< [FrameWarp] fFrameWarpTestTurn: a fixed turn in radians on every frame, to check the warp without a mouse
		const std::byte* mouse = nullptr;
		Gain yaw, pitch;
		double heading = 0, elevation = 0;
		bool havePrevious = false;
		uint32_t frames = 0, warped = 0;
		bool reportedThread = false;
	};

	inline State& Get()
	{
		static State state;
		return state;
	}

	/// Switches the warp on or off, at start and from the mod's menu. The mouse hook is put in the first time the
	/// warp is switched on and then stays; `installed` is "hook in and switched on", which is what every user checks.
	inline void SetEnabled(bool a_enabled)
	{
		auto& s = Get();
		s.enabled = a_enabled;
		if (a_enabled && !s.hooked && !s.unsupported) {
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::BSPCMouseDevice[0] };
			const auto poll = *reinterpret_cast<const std::uint8_t* const*>(vtbl.address() + 8);
			// mov r8d,[rcx+0x74] at +0x10: the layout this was written against.
			static constexpr std::uint8_t expected[] = { 0x44, 0x8B, 0x41, 0x74 };
			if (!poll || std::memcmp(poll + 0x10, expected, sizeof(expected)) != 0) {
				logger::warn("[FrameWarp] off: this game version's mouse code is not the one this was written for");
				s.unsupported = true;
			} else {
				// The game's main thread may poll at any moment: the original is known before the thunk is reachable.
				MousePoll::func = REL::Relocation<decltype(MousePoll::thunk)>(reinterpret_cast<std::uintptr_t>(poll));
				vtbl.write_vfunc(1, MousePoll::thunk);
				s.hooked = true;
			}
		}
		const bool on = a_enabled && s.hooked;
		if (on != s.installed) {
			s.havePrevious = false;
			++s.frameSerial;  // a depth captured before the switch is not this frame's
			logger::info("[FrameWarp] {}", on ? "on (rotation only); needs an upscaler mode and no frame generation" : "off");
		}
		s.installed = on;
	}

	/// Once, with the other hooks.
	inline void Install()
	{
		auto& s = Get();
		CSimpleIniA ini;
		ini.SetUnicode();
		ini.LoadFile(kIniPath);
		s.log = ini.GetBoolValue("FrameWarp", "bFrameWarpLog", false);
		s.testTurn = ini.GetDoubleValue("FrameWarp", "fFrameWarpTestTurn", 0.0);
		s.maskDepth = static_cast<float>(ini.GetDoubleValue("FrameWarp", "fFrameWarpMaskDepth", 0.1));
		SetEnabled(ini.GetBoolValue("FrameWarp", "bFrameWarp", false));
		s.loaded = true;
	}

	/// True on the window thread: the game's window procedure adds raw mouse movement to the device's counters
	/// there, so that is the one thread that may dispatch input and read them. (The game's Poll takes and zeroes
	/// them from its main thread, measured 2026-12-11: another thread. That hand-over is the game's own.)
	inline bool OnInputThread(HWND a_window)
	{
		return a_window && GetWindowThreadProcessId(a_window, nullptr) == GetCurrentThreadId();
	}

	/// Once per presented frame, BEFORE any command list of the frame is opened (PeekMessage also delivers sent
	/// messages, so window code can run in here). Movement that arrived since the game's Poll is still in the
	/// message queue: let the game's own window procedure count it.
	inline void PumpLateInput(HWND a_window)
	{
		auto& s = Get();
		if (!s.installed || !OnInputThread(a_window)) return;
		MSG message;
		for (int i = 0; i < 512 && PeekMessageW(&message, nullptr, WM_INPUT, WM_INPUT, PM_REMOVE); ++i) {
			if (message.message == WM_QUIT) {
				// PeekMessage returns WM_QUIT whatever the filter: hand it back to the game's own loop.
				PostQuitMessage(static_cast<int>(message.wParam));
				break;
			}
			DispatchMessageW(&message);
		}
	}

	/// For the frame about to be shown, after PumpLateInput. Fills NVIDIA's matrix pair and returns true when the
	/// world image should be warped. Always call it once per presented frame when installed: it also does the
	/// measuring.
	inline bool Compute(HWND a_window, bool a_allowed, float a_matrices[32])
	{
		auto& s = Get();
		if (!s.installed) return false;
		const bool inputThread = OnInputThread(a_window);
		if (!s.reportedThread && MousePoll::thread.load(std::memory_order_relaxed) != 0) {
			s.reportedThread = true;
			logger::info("[FrameWarp] Present runs on {}", inputThread ? "the window thread" : "another thread than the window's: no warp");
		}
		if (!inputThread) {
			s.havePrevious = false;
			return false;
		}
		{
			// Looked up every frame: the device can be replaced.
			s.mouse = nullptr;
			const auto* manager = RE::BSInputDeviceManager::GetSingleton();
			const auto* device = manager ? manager->devices[std::to_underlying(RE::INPUT_DEVICE::kMouse)] : nullptr;
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::BSPCMouseDevice[0] };
			if (!device || *reinterpret_cast<const std::uintptr_t*>(device) != vtbl.address()) return false;
			s.mouse = reinterpret_cast<const std::byte*>(device);
		}

		const int consumedX = MousePoll::consumedX.exchange(0, std::memory_order_relaxed), consumedY = MousePoll::consumedY.exchange(0, std::memory_order_relaxed);

		Mat3 clip{};
		bool camera = false;
		DirectX::XMMATRIX viewProj = DirectX::XMMatrixIdentity();  // row vectors: clip = p * viewProj
		if (const auto* data = Util::GetWorldCameraStateData()) {
			float m[4][4];
			std::memcpy(m, data->camViewData.viewProjUnjittered, sizeof(m));
			float dir[4];
			std::memcpy(dir, &data->camViewData.viewDir, sizeof(dir));
			// Row vectors (clip = p * M) or the transpose: take the one that puts viewDir on the screen centre.
			for (int transposed = 0; transposed < 2 && !camera; ++transposed) {
				static constexpr int rows[3] = { 0, 1, 3 };
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j) clip.m[i][j] = transposed ? m[rows[i]][j] : m[j][rows[i]];
				double c[3]{};
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j) c[i] += clip.m[i][j] * dir[j];
				camera = c[2] > 1e-6 && std::abs(c[0]) < 0.01 * c[2] && std::abs(c[1]) < 0.01 * c[2];
				viewProj = DirectX::XMLoadFloat4x4(reinterpret_cast<const DirectX::XMFLOAT4X4*>(m));
				if (transposed) viewProj = DirectX::XMMatrixTranspose(viewProj);
			}
		}
		Mat3 identity{};
		double heading = 0, elevation = 0;
		camera = camera && Homography(clip, 0, 0, identity, &heading, &elevation);
		if (!camera) {
			s.havePrevious = false;
			return false;
		}
		if (s.havePrevious) {
			s.yaw.Learn(std::remainder(heading - s.heading, 6.283185307179586), consumedX);
			s.pitch.Learn(elevation - s.elevation, consumedY);
		}
		s.heading = heading;
		s.elevation = elevation;
		s.havePrevious = true;

		int lateX, lateY;
		std::memcpy(&lateX, s.mouse + 0x74, 4);
		std::memcpy(&lateY, s.mouse + 0x78, 4);

		const auto* ui = RE::UI::GetSingleton();
		const bool driving = s.yaw.value != 0.0 && s.pitch.value != 0.0 && s.yaw.agreed && s.pitch.agreed &&
		                     ui && ui->menuMode == 0 && ui->freezeFramePause == 0;
		bool warp = a_allowed && (s.testTurn != 0 || (driving && (lateX != 0 || lateY != 0)));
		Mat3 h{};
		if (warp) {
			// shortcut: a large late turn shows too much stretched edge; cap it instead of filling holes.
			constexpr double limit = 0.12;
			Mat3 turn{};
			warp = Homography(clip, s.testTurn != 0 ? s.testTurn : std::clamp(s.yaw.value * lateX, -limit, limit), s.testTurn != 0 ? 0.0 : std::clamp(s.pitch.value * lateY, -limit, limit), h, nullptr, nullptr, &turn);
			if (warp) {
				// NVIDIA's pair: M takes a clip position of the picture to show to the clip position in the
				// rendered one (the world turned around the eye), then inverse(M). Row vectors, row-major.
				using namespace DirectX;
				XMVECTOR determinant;
				const XMMATRIX inverse = XMMatrixInverse(&determinant, viewProj);
				XMVECTOR eye = XMVector4Transform(XMVectorSet(0, 0, 1, 0), inverse);
				const float w = XMVectorGetW(eye);
				warp = std::abs(XMVectorGetX(determinant)) > 1e-20f && std::abs(w) > 1e-12f;
				eye = XMVectorScale(eye, warp ? 1.0f / w : 0.0f);
				XMFLOAT4X4 rotation;
				XMStoreFloat4x4(&rotation, XMMatrixIdentity());
				for (int i = 0; i < 3; ++i)
					for (int j = 0; j < 3; ++j) rotation.m[i][j] = static_cast<float>(turn.m[j][i]);
				const XMMATRIX matrix = inverse * XMMatrixTranslationFromVector(XMVectorNegate(eye)) * XMLoadFloat4x4(&rotation) *
				                        XMMatrixTranslationFromVector(eye) * viewProj;
				XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(a_matrices), matrix);
				XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(a_matrices + 16), XMMatrixInverse(nullptr, matrix));
				for (int i = 0; i < 32; ++i) warp = warp && std::isfinite(a_matrices[i]);
			}
		}
		if (warp) ++s.warped;
		if (s.log && ++s.frames % 600 == 0) {
			logger::info("[FrameWarp] {} of 600 frames warped; rad/count yaw={:.6f} pitch={:.6f}; driving={} allowed={} last late=({}, {})",
				std::exchange(s.warped, 0), s.yaw.value, s.pitch.value, driving, a_allowed, lateX, lateY);
		}
		return warp;
	}
#endif
}
