# Upscaling 1.8.1 on Linux (Proton)

This fork exists for one reason: to make Upscaling 1.8.1 (`jarari/fo4test`, branch `test/dlss-nr`, commit
`c550b17`) run under Proton without losing the graphics device and without losing frame rate, and to hand the
result back to the author. It is not a separate release line. Everything Linux-specific sits on the branch
`linux-proton`, on top of `c550b17`, so it can be read, taken or rejected piece by piece.

Nothing here was built with MSVC or run on Windows. See "Windows" below for what that means.

## The short version

On Proton the game's D3D11 device is DXVK and the plugin's D3D12 device is vkd3d-proton: two Vulkan devices in
one process that hand every frame back and forth. Three separate things went wrong on that boundary. Each was
reproduced outside the game with a small test program (`tests/linux`) before it was fixed.

| # | What went wrong | Where | Fix in this fork |
|---|---|---|---|
| 1 | A shared D3D12 fence signalled twice per frame from a GPU queue can go **backwards** in Proton's emulation. A wait registered after that is never released; 5 s later DXVK declares the D3D11 device lost. | Proton (`dlls/win32u/vulkan.c`, `semaphore_process`) | `src/InteropRelay.h`: GPU queues signal private fences only; one thread per direction carries the value across with CPU `Signal` calls. |
| 2 | With the upstream fence layout 40-50 % of frames lost 10 ms: a waiter on the device that created a semaphore is only woken on a ~10 ms poll when the signal comes through the other device's handle. | NVIDIA driver 620.85.02 (seen with plain Vulkan, no Wine) | Gone with the relay: no GPU queue signals a shared fence any more. |
| 3 | The game froze on the desktop within seconds to minutes: DXVK's `vkQueuePresentKHR` and vkd3d's `vkQueueSubmit2` stood still together inside the driver until DXVK's 5 s watchdog. | NVIDIA driver on an X11 screen; the plugin's order of calls made it possible | `src/InteropPresentGate.h` and `DX12SwapChain::OrderD3D12PresentBeforeD3D11Wait`: ordering rules so that neither device has a submitted GPU wait for work that is still queued behind a window-system call of the other. The D3D12 presenter is kept so this costs almost nothing. |

Two more things are in the branch because they were found on the way:

- **Character-creator crash** (`Fallout4.exe+06F0362` on 1.11.240). `ScopedProxyImageSpaceDimensions` writes the
  render size into `BSGraphics::State` on the render thread. The LooksMenu face pick runs on a job thread, reads
  those fields while they hold the scaled size and passes them to `NiCamera::WindowPointToRay`, which rejects a
  cursor outside the smaller area and leaves the ray uninitialised; the game ignores the failure. The plugin now
  publishes the true size and corrects the two arguments at that one call (`src/Upscaling.cpp`,
  `InstallLooksMenuRayCorrection`, 1.11.240 only, checked byte for byte before it is patched). This one is not
  Linux-specific in principle; it was only seen here.
- **A record of what happened** when the bridge fails: `src/InteropTrace.h` keeps the last 8,192 fence calls,
  and when a relay thread fails the state of both threads, that list and the shared fence as D3D11 sees it are
  written to `Upscaling.log`. This is what made cause 3 findable.

## What a user gets

Test machine: laptop, RTX 5070 Ti Mobile, NVIDIA 620.85.02, X11 (Openbox), `proton-cachyos-slr` 11.0 (DXVK
v3.1.1-97, vkd3d-proton 3.1.0), game 1.11.240, 2560x1600.

Unmodified 1.8.1 on this machine: three play sessions, three lost devices within minutes. All three end with
one hand-off that is never released, then DXVK's watchdog. Two of them also logged NVRM Xid 32, which is not
explained.

Game, SanctuaryExt, 2560x1600, three 20 s samples per mode on a headless gamescope screen (the numbers compare
the modes with each other; a desktop can differ):

| arrangement | upscaler off | DLAA | DLSS Quality | DLSS Performance |
|---|---|---|---|---|
| CPU waits (`iInteropSync = 2`) | 100-108 | 53-58 | not measured | 72-73 |
| GPU waits, D3D11 presents, queue drained before Present (`iPresenter = 1`) | 101-105 | 67-68 | 85-86 | 100 |
| GPU waits, D3D12 presents, ordering step (**the default**) | 97-103 | 76 | 99-102 | 104-108 |

In this place the game is limited by the CPU at about 100 fps, so DLSS Quality and Performance now cost
nothing there. What DLAA still costs is GPU time: DLSS itself is 2.2 ms per frame at 2560x1600, about 0.8 ms
is the round trip through the two relay threads, about 1.8 ms the extra passes and copies.

Where the lost frames were, from the plugin's own profiler (`[Testing] bProfileFrameTiming`):

- CPU waits: the render thread stands in `CPU:Interop.D3D11ReuseWait` 6.8 ms every frame.
- D3D11 presents behind the drain: `CPU:Present.D3D12QueueDrain` 5.6 ms per frame with DLAA, 2.4 ms with DLSS
  Quality, 0.9 ms with Performance. vkd3d can only submit the frame's D3D12 list after the D3D11 fence that list
  waits for, so the drain is the render thread waiting for the GPU to finish the D3D11 scene.
- Default: `CPU:Interop.D3D12PresentGate` 1.1 ms per frame with DLAA (the GPU is the limit there, the thread
  would wait somewhere anyway), 0.3 ms with DLSS Quality.

Stability of this arrangement: 10-minute DLAA runs in the game at 74-77 fps, a 20-minute play session on the
real desktop through every DLSS quality mode, and the test program for 2 x 300 s on the real desktop: no lost
device, none of Proton's warning lines (`resetting semaphore`, `wait timed out`).

**What exactly ran.** The two GPU-wait rows of the table and the play session above were made with
`iInteropSync = 1` written in the ini (the CPU-wait row with the value that was automatic then), on the build
before this commit's last change. That last change makes the same arrangement the
automatic choice (`iInteropSync = 0`); it is one line in `LinuxSupport::InteropCpuSync`. The in-game run of the
automatic choice is recorded under "Default check" at the end of this file.

## The causes in detail

### 1. Proton's shared fence can go backwards

Proton emulates a shared D3D12 fence in win32u: every `Signal` or `Wait` a GPU queue makes on it becomes a
pending operation with its own Vulkan semaphore, and one helper thread per device (`signaller_worker`) turns
finished signal operations into the fence value (`semaphore_process`). The helper checks a fence's pending
signals one after the other. With two outstanding, A (value a) and B (value b > a):

1. A is checked: not finished.
2. Both finish on the GPU.
3. B is checked: finished. The fence value becomes b.
4. Next pass: A is finished. The value is set to a, and because a < b this is recorded as a reset
   (`warn:winevulkan:semaphore_process resetting semaphore ... virtual value` with `WINEDEBUG=warn+vulkan`).
5. A wait for b registered after that is skipped until somebody signals b or more again, and the only one who
   would is the device that is now blocked.

The plugin signals each fence twice per frame (after the scene, after the UI), which is this pattern.
`tests/linux/fence-bridge --mode gpu` does the same hand-off without the game: 3 of 5 runs lost the device after
24,000 to 88,000 frames. With the relay: over 1,000,000 frames, no reset, no wrong pixel.

What is proven: the reset happens and ends the test program this way. What is not: that every one of the three
game sessions died of exactly this (their logs show the unreleased hand-off, not the reset line, because Proton's
warnings were not being recorded then).

A fix on Proton's side would be to decide completion newest-first and apply values oldest-first. Not reported
to Valve yet.

### 2. DXVK's 5-second rule

DXVK treats a D3D11 submission that has not finished within 5 seconds as a lost device (`dxvk_queue.cpp`,
"Timeout occured, GPU likely hung"), and `ID3D11DeviceContext4::Wait` on a fence is such a submission. On
Windows that wait may take as long as it likes. This is why every stall on the bridge ends as
`DXGI_ERROR_DEVICE_REMOVED` on Linux instead of a hitch.

### 3. Window-system calls of the driver and the other device

Seen with thread stacks taken during the stall, on the real X11 screen:

    dxvk-submit : win32u_vkQueuePresentKHR -> libGLX_nvidia -> libnvidia-glcore ...
    vkd3d_queue : thunk64_vkQueueSubmit2 -> win32u queue_submit -> libnvidia-glcore -> pthread_mutex_lock

and vkd3d's own queue timeline (`VKD3D_QUEUE_PROFILE`) shows one `vkQueueSubmit2` lasting 5,112 ms in the game.
The D3D11 picture waits (GPU wait) for a D3D12 result; vkd3d hands D3D12 work to the driver from its own queue
thread some time after `ExecuteCommandLists`; if DXVK reaches Present first, the two block each other.
`fence-bridge --mode relay --present 1` on the desktop: device lost in 4 of 6 runs (after 3 to 180 s). Never on
gamescope or Xvfb.

The mirror image exists. When the D3D12 device presents instead, vkd3d makes its window-system calls on the
queue thread, in order with the command lists. On Xvfb vkd3d re-creates its Vulkan swapchain a few frames in:
the queue thread stays inside the driver under `vkDestroySwapchainKHR` while DXVK holds a GPU wait for a D3D12
value queued behind that call. `fence-bridge --mode relay --present12 1` under `xvfb-run`: dead within 7 frames,
3 of 3 runs; clean with CPU waits; clean with the ordering step.

One reading fits both, and it is **not proven** (no driver symbols): some window-system calls of the driver wait
for everything the process has submitted, on both Vulkan devices. Whatever the mechanism, the rule that follows
holds in every test: a device must not have a submitted GPU wait for work that is still queued behind such a
call of the other device.

How the plugin keeps that rule:

- **D3D12 presents (default with GPU waits on Wine).** The plugin starts with the D3D12 presenter anyway; upstream
  leaves it after 30 frames unless frame generation or ENB needs it. Here it is kept. Before the first D3D11
  GPU wait after a D3D12 Present, D3D11 is flushed and the CPU waits (5 s limit) for that Present's own fence
  value, which the queue signals right after the Present. The same order is applied to the Present made while
  the window is minimized.
- **D3D11 presents** (a change of the frame generation provider, or `iPresenter = 1`). Before the D3D11
  Present vkd3d is asked to hand over everything queued so far (`ID3D12DXVKInteropDevice::LockCommandQueue`,
  its own interface for this). That call has no time-out, so it runs on a helper thread and the render thread
  gives it 5 s. If vkd3d does not offer or refuses the drain while GPU waits are queued, the bridge counts as
  lost and nothing is presented: there is no other check with a time limit.

## Settings

`Data/MCM/Settings/Upscaling.ini`, section `[Linux]`. All default to 0 and none needs to be written; on Windows
every automatic value resolves to upstream behaviour.

| key | 0 (automatic) | 1 | 2 |
|---|---|---|---|
| `iInteropFences` | relay on Wine/Proton | upstream shared fences | always relay |
| `iInteropSync` | GPU waits (CPU waits on Wine/Proton only if the relay is switched off) | GPU waits | CPU waits |
| `iPresenter` | D3D12 always, with GPU waits on Wine/Proton | upstream choice | D3D12 always |
| `iPresentGate` | on, with GPU waits on Wine/Proton | off | on |

`iInteropSync = 2` is the fallback if GPU waits misbehave on some setup: slower (see the table), but then no
shared fence exists at all and D3D11 never holds a submission that depends on the other device.
`iPresentGate = 1` is for measurements only; on a real X11 screen it is the configuration that froze.

The first lines the plugin writes to `Upscaling.log` say what was chosen:

    [Linux] interop fences=relay (iInteropFences=0)
    [Linux] wine=11.0 interop sync=GPU waits (iInteropSync=0)
    [Linux] presenter=D3D12 always (iPresenter=0)
    [Linux] present gate=on (iPresentGate=0)

## Frame Warp (experimental, off by default)

In the Upscaling menu, enable **NVIDIA Reflex 2 Frame Warp** beside NVIDIA Reflex. This turns the world image by the
mouse movement that arrived after the game sampled input. The HUD is drawn separately and stays still.
Reflex low latency and Frame Warp have separate switches. Close the menu to save changes.

Use an upscaler mode and supply `nvngx_latewarp.dll` separately in `F4SE/Plugins/Upscaling/Streamline/`.
The mod calls feature 15 through Streamline's NGX core. If the runtime is missing or NGX cannot load it, the
game keeps the original picture. The log identifies feature creation and any NGX failure.

These are the defaults in `Data/MCM/Settings/Upscaling.ini`. Existing settings carry over.

```ini
[FrameWarp]
bFrameWarp = 0
bFrameWarpEdges = 1
bFrameWarpWithFrameGeneration = 0
bFrameWarpLog = 0
fFrameWarpMaskDepth = 0.1
fFrameWarpTestTurn = 0
```

### Fast turns and frame generation

- **Correct Frame Warp edges** applies only when Frame Warp runs. A turn reveals pixels beyond the rendered
  picture. The NVIDIA runtime can show the original view through those gaps, leaving a moving rectangular edge.
  The correction projects the four corners through the same late camera transform and fits a strip of visible
  scenery into the exposed area. The centre keeps NVIDIA's result. Each side uses a separate smooth curve.
  Fast turns can stretch peripheral detail. The game has no samples for new objects outside the original image.
- The normal turn limit remains 0.12 radians per axis. A highly magnified scope can run out of image much sooner.
  When that happens the correction limits both axes together to keep the aim ray in the undistorted area.
- **Allow Frame Warp with DLSS-G** is a separate opt-in. It warps each real frame before interpolation.
  With edge correction enabled, Tux also reprojects separate depth and motion inputs for DLSS-G, including
  the return to an unwarped camera when the mouse stops. DLSS upscaling keeps its original inputs.
  Only consecutive frames with matching render sizes can share warp history. A generated frame gets no
  independent mouse update. This combination is experimental. FSR and XeSS frame generation disable Frame Warp.
- Streamline uses one set of common camera constants per frame. Tux leaves those at the render camera and
  includes the late turn in the motion vectors. See the [DLSS-G integration checklist](https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md).
- For an A/B check, keep Frame Warp on and toggle **Correct Frame Warp edges**. With DLSS-G active the
  switch also toggles guide correction. Compare fast turns against open sky, then stop and reverse direction.
  Check the weapon, reticle and HUD separately. The first use of each pass can compile a shader.
  `bFrameWarpLog = 1` adds a summary every 600 frames. `fFrameWarpTestTurn` applies a fixed turn in radians
  for diagnosis. Leave it at zero for play.

For offline camera checks and optional D3D12 verification see [the test instructions](tests/linux/frame-warp/README.md).

### Earlier gameplay checks (1.8.1-tux1, before edge correction)

- First person: the runtime is given a flat depth at the colour's size; the warp is a pure turn of the camera,
  for which depth does not matter.
- Third person: the camera circles the character, so the late turn is made about the character (the point on
  its upright axis nearest the line of sight) and the runtime gets the scene's real depth, resampled to the
  colour's size. Without that depth (no DLSS) third person is not warped. Test turn at DLAA and DLSS Quality: the
  world moved 70-90 px, the character stayed within the ~20 px its idle animation moves between runs; fine
  speckle along depth edges. In play: "still some jitter but very good".
- The game scales mouse speed with the zoom (measured: 0.00138 rad per count at the hip, 0.00028 through one
  scope). The factor is therefore measured per zoom level, a level seen before is reused at once, and nothing is
  warped while the zoom changes. Before this a scope jittered badly; fixed in play with one rifle scope.
- With DLSS-G active, the earlier build warped every real frame in a test run and kept the original motion and
  depth. It measured about 63 real fps against 66 without the warp. These numbers predate the new passes.
- Measured under Proton (RTX 5070 Ti, 2560x1600): the runtime evaluates every frame at DLAA, DLSS Quality and
  Performance; a 0.05 rad test turn shifts the picture 42 px, as computed; cost with a warp on every frame about
  4-5 fps. One play session with a real mouse: 58 to 447 of 600 frames warped, no failure.
- Arms and weapon stay where they are: a mask (every pixel whose depth is below `fFrameWarpMaskDepth`, default
  0.1) is given to the runtime as its no-warp mask. It needs DLSS as the upscaler (the mask is built from the depth
  DLSS is given). Checked at DLAA and DLSS Quality with a drawn pistol: world shifted, pistol and hands unmoved.
- The mod's menu has the switch ("NVIDIA Reflex 2 Frame Warp", beside the Reflex setting, which is independent of
  it); it works without a restart and is saved with the other settings. The switch itself has only been compiled,
  not clicked in the game.
- The final build was run in the game with the test turn (600 of 600 frames warped, no device lost); a session
  with a real mouse was only done on an earlier build.
- Not done: warping the generated frames themselves, camera movement (walking), see-through (picture-in-picture)
  scopes, FSR/XeSS frame generation with the warp, any test on Windows.

## What is not covered

- One machine, one GPU vendor, one driver, one Proton build, X11. No AMD or Intel GPU, no Wayland session, no
  Steam Deck. Cause 3 was seen on NVIDIA only; whether other drivers have it, and what the ordering costs
  there, is unknown.
- Frame generation: switched on and off once in a play session without a fault, not measured, not soaked.
  Presents a frame generator makes on its own threads are not ordered by the gate.
- Minimize and restore: ordered in code, not exercised.
- FSR and XeSS upscaling: built, not measured (all measurements are DLSS).
- A known gap with GPU waits: the relay's CPU `Signal` on the one shared fence waits for Proton's helper thread
  without a deadline (`update_sem_poll_wait_processed_locked`). If that helper ever stopped, DXVK's watchdog
  would end the session after 5 s. Not seen in any run.
- One run died 17 s after start with an access violation in `XAudio2_7.dll+1A498` on the audio thread, before
  any test step. Seen once; cause not looked for.

## Windows

Nothing in this branch was compiled with MSVC or started on Windows.

Behind the Wine check (`LinuxSupport::IsWine()`, `wine_get_version` in ntdll) and therefore meant to be
inactive on Windows: the relay, the presenter choice, both gates. Not behind it, so worth a look before
merging:

- the `InteropTrace` wrappers around the fence calls (one ring-buffer write per call),
- `DX12SwapChain::WaitForCommandFence`: the fence event is one handle per waiting thread that is never closed
  (a wait that timed out leaves its registration with the fence), a fence value of `UINT64_MAX` and a removed
  D3D11 device count as a lost bridge, and a failed wait writes the trace,
- the face-pick correction (1.11.240 only),
- `M128F(v, i)` in `include/PCH.h` and its uses in `src/Util.cpp` (clang has no `.m128_f32`),
- `#include "detours/Detours.h"` with the file's real capitalisation,
- `xmake.lua`: the Linux-only lines sit behind `is_host("linux")`; a Windows host gets the original rules,
  packages and flags, plus two `clang_cl::` flags that MSVC's `cl` does not see.

## Building on Linux

What was used: clang-cl and lld-link 23.1, xmake 3.1.3, Microsoft's CRT and SDK laid out by
[xwin](https://github.com/Jake-Shadle/xwin) (`xwin splat --use-winsysroot-style`; this means accepting
Microsoft's licence for them).

    xmake f -p windows -a x64 --toolchain=clang-cl --sdk=<winsysroot> --mrc=<winsysroot>/bin/x64/rc.exe \
        -m releasedbg --policies=package.cmake_generator.ninja -y
    xmake build

xmake looks for the Visual Studio tool names inside the SDK folder, so `<winsysroot>/bin/x64` held stand-ins:
`cl.exe` (a script that runs `clang-cl`), `link.exe` (runs `lld-link`; in `-lib` mode `llvm-lib` with `/opt:*`
removed, also inside response files), `rc.exe` (`llvm-rc` with the SDK include folders), links for `lib`, `mt`
and `ml64` to their LLVM tools, and `x64` links next to xwin's `x86_64` library folders.

Three header-only packages are taken from `extern/vendor` instead of xmake's packages on a Linux host (their
package builds do not pass in a clang-cl cross build): `magic_enum` v0.9.7 (v0.10 fails on `DXGI_FORMAT`),
`DirectX-Headers` v1.619.5, `DirectXTK` (only `Inc/SimpleMath.h`). `extern/` is ignored by git as upstream
has it, so they are cloned by hand, like Streamline, FidelityFX and XeSS.

On a Linux host `xmake.lua` also replaces the builder's folders (home, project parent, SDK, xmake's package
folder) with short fixed names in the DLL and the debug information.

## Tests without the game

`tests/linux/README.md`. `fence-bridge` compiles this plugin's real `InteropRelay.h` and `InteropPresentGate.h`
and runs the per-frame hand-off as fast as it can. Every frame a changing pixel is passed D3D11 -> D3D12 ->
D3D11 through shared textures behind each of the two signals, and every fourth frame both are read back and
checked, so a fence released early shows up as a wrong pixel. `xdev-semaphore` holds the two native Vulkan
programs behind cause 2.

## Default check

In-game run of the automatic settings (all four `[Linux]` keys at 0) with the build of commit `43ab62e`
(`Upscaling.dll` sha256 `011a826e1ad75ccec68d5b1dba93ac396562f3e47b2351cd78cbaf6e139c13da`), same machine,
same scene, headless gamescope screen, made two days after the measurements above.

The log of every run with an upscaler showed, each with its setting at 0:

    [Linux] interop fences=relay (iInteropFences=0)
    [Linux] wine=11.0 interop sync=GPU waits (iInteropSync=0)
    [Linux] presenter=D3D12 always (iPresenter=0)
    [Linux] present gate=on (iPresentGate=0)

(With the upscaler off the gate line is absent: the plugin decides the gate at its first GPU wait.)
No lost device and none of Proton's warning lines in any run, including a 10-minute DLAA run (66-72 fps).

That session was about 10 % slower as a whole than the one the table above comes from, with the upscaler off
too; why was not looked into. So the comparison that counts is the previous build with `iInteropSync = 1`
against this build with everything automatic, run back to back (three 20 s samples each):

| mode | previous build, `iInteropSync = 1` | this build, automatic |
|---|---|---|
| upscaler off | 86 / 91 / 91 | 89 / 96 / 95 |
| DLAA | 68 / 70 / 70 | 71 / 71 / 69 |
| DLSS Quality | 95 / 97 / 95 | 97 / 95 / 94 |

An earlier pass the same evening, this build only: DLSS Performance 101 / 102 / 96, DLSS Quality 97 / 92 / 87,
DLAA 69 / 69 / 69. After the DLSS Performance run the game did not answer the test's quit request in time and
was ended by force; the measurement had completed. Seen once, cause not looked for.
