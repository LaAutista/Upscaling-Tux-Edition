# Linux test programs

Small programs that show the Proton-side problems described in `LINUX.md` without the game, and check the
plugin's answer to them. They were written for one machine (NVIDIA 620.85.02, X11, Proton 11); results on
other setups are exactly what is unknown.

## fence-bridge

A Windows program run under Proton. It creates a D3D11 device (DXVK) and a D3D12 device (vkd3d-proton) and
repeats the plugin's per-frame hand-off as fast as it can. It compiles the plugin's real
`src/InteropRelay.h` and `src/InteropPresentGate.h`. Every frame a changing pixel goes D3D11 -> D3D12 -> D3D11
through shared textures, once behind each of the frame's two signals; every fourth frame both pixels are read
back and checked, so a fence that is released early shows up as a `payload error`.

    WINSYSROOT=<xwin sysroot> ./build.sh
    PROTON=<Proton "files" folder> WINEPREFIX=<prefix> WINEDEBUG=+timestamp,warn+vulkan ./run.sh out.log [options]

The last line of the log is `RESULT ... ok=1` or `ok=0`; the exit code is 0 only for a clean run.

| options | what it is | seen here |
|---|---|---|
| `--mode gpu` | upstream layout: GPU queues signal the shared fences | about 284 fps; 3 of 5 long runs lost the device after Proton's `resetting semaphore` line |
| `--mode relaycpu` | relay, CPU waits (`iInteropSync = 2`) | about 1,500 fps; 1,000,000+ frames clean |
| `--mode relay` | relay, GPU waits (the plugin's default) | about 1,300 fps, clean |
| `--mode relay --present 1` | D3D11 presents to a window, no gate | **on a real X11 screen**: device lost in 4 of 6 runs within 3 minutes; clean on gamescope and Xvfb |
| `... --present 1 --present-gate 2` | the same with the queue drain before Present | 300 s clean on the real screen |
| `--mode relay --present12 1` | the D3D12 device presents, no ordering step | **under `xvfb-run`**: dead within 7 frames, 3 of 3 |
| `... --present12 1 --present12-gate 2` | the plugin's ordering step | clean (Xvfb, and 2 x 300 s on the real screen) |

Useful extras: `--seconds S`, `--pace-us 25000 --work 40` (game-like pacing instead of flat out; the real-screen
runs used it), `--win 200` (window width), `--fail-after S` (tells the relay threads a device was removed after S
seconds, to show the failure record), `--skip-wait12 1` (deliberately broken: proves the pixel check notices).

`--present` and `--present12` open a window. `xvfb-run -a -s "-screen 0 1280x800x24" ./run.sh ...` keeps it off
the screen; the D3D11 present stall needs the real screen.

## xdev-semaphore

Two native Vulkan programs (no Wine), `./build.sh`:

- `xdev_sem`: a timeline semaphore shared between two `VkDevice`s. Measures how long a thread blocked in
  `vkWaitSemaphores` on one device takes to notice a signal made through the other device's handle. Here:
  0.08 ms when the creating device signals, 6.9 ms on average (worst 10.4 ms) when the importing device signals.
- `gpu_pair`: a worker watching several timeline semaphores with `VK_SEMAPHORE_WAIT_ANY`, as Proton's
  `signaller_worker` does, while two submissions finish microseconds apart.
