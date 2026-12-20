# PS5 + PS VR2 homebrew: hardware and platform notes

What building Pulse taught us about the jailbroken PS5 as a platform for PS VR2 games. Written so a developer (or an AI assistant)
starting another game does not have to rediscover it. Tags: **[V]** verified on hardware (a Pro, firmware 13.60 unless noted),
**[U]** implemented or inferred but not verified, **[?]** open. Code: `platform/`, `ps5/`. Controller details: `SENSE-CONTROLLERS.md`.

## Stack
- Native title built with the ps5-opengl SDK (Mesa OpenGL 4.6 core via EGL on the console's GPU), the native app boilerplate and the PS5
  Payload SDK. `ps5/build.sh` stages and builds; the output is an app folder (`eboot.bin`, `sce_module/`, `sce_sys/`, `assets/`). [V]
- The app folder is mounted from USB (ShadowMountPlus) and appears on the home screen. FTP to the console is on port 2121 and only works
  right after the jailbreak is loaded. You cannot overwrite files of a running title (FTP 550): close the game first. [V]
- A title that returns from `main()` or calls `exit()` is killed with a crash report. Quit by `sceSystemServiceLoadExec("exit", nullptr)`.
  Closing from the PS menu still shows "something went wrong" [?]; the in-game Quit does not.
- The PS button belongs to the system. `platform::poll()` quits on Create + Options held for 1 s. [V]

## Sandbox and storage
- libc `opendir()` fails with `EPERM` on `/mnt`, `/mnt/usb0`, `/data`, `/download0` and `/app0/assets/songs`. **But raw `open(path, O_RDONLY | O_DIRECTORY)` followed
  by `getdents()` lists `/app0/assets/songs`** (192 entries, 304 songs below it). `fopen()` of files in the app folder and writes to
  `/download0` work. The other roots have not been retried with the raw call [?]; the game keeps an `index.txt` list as a last resort. [V]
- `getdents()` on a title folder on internal storage (`/data/homebrew/<TITLEID>`) needs a read of at least 64 KiB: smaller ones fail with `EINVAL` or list
  nothing, while 8 KiB was enough from USB. The result can be padded with records whose `d_fileno` is 0, which must be skipped. 64 KiB lists `/app0/assets/songs`
  from internal storage and `/download0/songs` [V]; the 8 KiB failure comes from issue #1 and other titles' measurements [?].
- `/mnt/usbN` and `/data` are visible to a title only through ShadowMountPlus fakelib binds (`/data` always, `/mnt/usb0` only when the title runs from USB). `/mnt/usb0/songs` lists from a USB install. [V]
- User music belongs outside the app folder: a store update replaces it and an uninstall deletes it (from the store's docs). `/download0` is a fixed image
  (`downloadDataSize` 256 MiB in `param.json`; `/user/download/<TITLEID>/download0.dat` on the console) shared with the cache and scores, so it only suits a small library. [V]
- `/download0` is the title's persistent writable folder (settings, scores, cache). From FTP it appears at
  `/mnt/sandbox/<TITLEID>_000/download0/` only while the title runs. [V]
- The console keeps its own copies of `sce_sys` (icon, backgrounds, `param.json`) made when the title is first registered, in
  `/user/appmeta/<TITLEID>/` and `/user/app/<TITLEID>/sce_sys/`. Changing art in the app folder does not update them: copy the files there too. [V]
- Memory: the module heap is fixed (the build patches it to 256 MiB); ps5-opengl's own app heap defaults to 128 MiB and a title can ask for
  more with a strong `ps5_opengl_heap_size` (Pulse asks 1 GiB; the runtime falls back by halving). A 10-minute song used 143 MiB in total. [V]
  Free large buffers before allocating the next (loading a second song on top of the first crashed). [V]
- Time to decode and analyse on the console: about 1 s decode, 2-7 s analysis for 3.5-10 minute tracks. [V]
- Release scan (catalog): reports whether an app can leave the sandbox. Pulse's release has no network code and no loader/payload use and scores
  "no sign of leaving the sandbox". [V]

## Graphics
- EGL window surface from ps5-opengl (native handle 0); display mode and refresh are set before `eglInitialize`. 4.6 core, compute shaders,
  SSBOs, persistent mapped buffers, RGBA16F render targets all work. [V]
- The GL does not clip triangles at the eye plane: a large triangle with a vertex behind the camera disappears (menu slab vanished in one eye when the
  head turned). Tile big flat geometry or clip yourself. [V]
- On the console the bloom/post-process path was only used in the flat view; the headset path draws straight to the eye framebuffer. Drawing the
  flat view in VR mode crashed the title [V]; the loading screen is drawn through the eye path instead.
- Additive glow without depth write is hidden by any opaque geometry drawn after it: order passes accordingly. [V]
- Frame cost of the neon background in VR is unmeasured; Pulse ships it off by default on the console. [?]

## PS VR2 headset
- Libraries: `libSceHmd2` and `libSceVrTracker2` loaded with `sceSysmoduleLoadModule` + `sceKernelLoadStartModule` from the system library
  folder; functions by `sceKernelDlsym`, else by fixed export offsets. Structures follow the PS5VR project. [V] on 13.60
- Offsets: `platform/vr_exports.h` (from PS5VR's tables via `tools/gen-vr-exports.py`), one table per library build for 5.50-13.60.
  The first table whose anchor string matches the loaded library is used; the log says which ("by export offsets, table N").
  Only 13.60 is run with Pulse; PS5VR ran 13.60 and 12.40; others matched against the firmware's libraries only. [?] off 13.60
- Pipeline: eye buffers of 2048 x 2048 per eye (both eyes side by side in one 4096 x 2048 texture), rendered at 60 Hz and reprojected to 120 Hz;
  `waitSlot` paces the loop to the headset, `begin` gives the predicted eye poses, `submit` hands the buffer over. [V]
- The headset reads memory in the GPU's 64 KiB-block tiled layout. Copy the GL texture with a compute shader into a persistently mapped GL buffer
  (a mapped buffer is real direct memory with one address for CPU and GPU); a linear layout came out shifted. Three buffers rotate. [V]
- The TV mirrors the headset image once mirroring is enabled; the title must not present its own frames during VR. [V]
- Recentre: keep only the heading about the vertical axis. The tracker's first poses are stale; wait ~3 s of tracking before the automatic
  recentre, and give the user R3. A head-locked "press R3" hint helps when the menu starts off to one side. [V]
- Headset rumble: `sceHmd2SetVibration` level 0-25. [U]

## Controllers and input
- DualSense: `scePadOpen(user, 0, 0)`, `scePadReadState`. Sticks are bytes (0x80 centre); triggers 0-255.
- Sense controllers: pad types 3 (left) / 4 (right) registered with the tracker as devices 2 / 1; pose from `sceVrTracker2GetResult`, buttons and
  sticks from the ordinary `scePadReadState` (the VR-specific read does not work). Right-stick bytes alternate between two positions. [V]
  Full detail in `SENSE-CONTROLLERS.md`.
- Haptics on the Sense controllers: `scePadSetVibration` start + timed stop is implemented; whether it buzzes is unverified. [U]
- Finger touch, Create button on the left controller: not decoded. [?]

## Audio
`sceAudioOutInit`, `sceAudioOutOpen(0xFF, 0, 0, 256, 48000, FLOAT_STEREO)`; `sceAudioOutOutput` blocks until the port wants the next 256 frames, so
a thread that loops fill + output is paced by it. Keep the callback lock-free (try_lock, skip rather than wait). [V]

## Logging and debugging
- stderr goes to `/download0/ps5-opengl.log` (the runtime does this). Before the first frame it is out of reach, so early errors use
  `sceKernelSendNotificationRequest` pop-ups. Lines containing "error", "failed" or "no such" pop up automatically in `platform::log`. [V]
- Development builds also send each line as a UDP datagram to the PC in `loghost.txt` (port 9023); `tools/logsrv.py` prints them. Release builds
  compile this out. [V]
- Screenshots taken on the console are HDR JXR files under `/user/av_contents/photo/NPXS40087/<TITLEID>/`. `JxrDecApp -i in.jxr -o out.tif`
  then ffmpeg makes a PNG. [V]
- `test/hands.cpp` is a small title that shows the head and both sabers and probes which storage paths the sandbox allows.

## Open questions
Standard PS5 (not Pro) behaviour and speed; frame cost of the heavier backgrounds in VR; Sense haptics and finger touch; the "something went
wrong" on closing from the PS menu; the flat TV view flashing when the title presents its own frames; other firmware versions (offsets for 5.50-13.60
are in, only 13.60 run with Pulse).
