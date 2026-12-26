# MemoryWatchdog

MemoryWatchdog is a Beat Saber Quest mod (game version 1.40.8). It gives each
mod its own memory heap. It tracks memory per mod, detects memory corruption
and leaks, and writes a crash report that names the mod at fault.

## Features

- **Per-mod subheaps.** Each mod gets its own reserved memory area (subheap).
- **Forced allocation.** Memory calls from mod code go to that mod's subheap
  automatically. Game code keeps the normal system allocator.
- **Opt-in API.** A mod can also call the watchdog API to use its subheap and
  count its memory directly.
- **Redzones.** Each block has a guard area after it. The watchdog reports a
  write that goes past the end of a block.
- **Quarantine.** Free blocks are held back for a short time. The watchdog
  reports a write that goes to a freed block.
- **Suspect limits.** The watchdog marks a mod as a suspect if it grows fast
  or goes over its soft limit. A suspect mod cannot allocate past its hard
  limit.
- **Crash reports.** A signal handler writes the fault address, the register
  and stack frames, and the mod that owns the fault address.
- **Settings page.** A "MemoryWatchdog" button in the main menu Mods tab
  shows the stats and lets you change the default soft and hard limits.

## Limits

| Mod | Virtual reserve | Soft limit | Hard limit |
| --- | --- | --- | --- |
| SongCore | 32 GiB | 16 GiB | 28 GiB |
| Every other mod | 4 GiB | 1 GiB (default) | 3 GiB (default) |

You can change the default limits for normal mods on the settings page.
SongCore keeps its own large limits. Limits only apply to memory that the
watchdog tracks.

## How forced allocation works

1. The watchdog finds each loaded mod library and patches its GOT (PLT)
   entries for `malloc`, `calloc`, `realloc`, `free` and the C++ `new`/`delete`
   calls. It does the same for `libc++_shared.so`.
2. On each call, the wrapper walks the stack with frame pointers. It finds the
   first mod frame. It stops if it finds game code first.
3. If a mod called the function, the block comes from that mod's subheap. If
   game code called it, the call goes to the normal allocator.
4. `free` and `realloc` check if the pointer is inside a subheap. Both
   allocators share the same wrapper.

The watchdog does not hook game libraries (`libil2cpp`, `libunity`, `libmain`).
Memory calls from the watchdog's own code always use the normal allocator.
New mods that load late are found with `/proc/self/maps`.

## Settings page

Open the Mods tab in the main menu and select **MemoryWatchdog**. The page
shows:

- the watchdog API version and the subheap sizes,
- the default soft and hard limits,
- the number of tracked mods,
- a line for each tracked mod: current size, hard limit, peak size, denied
  allocations and suspect state.

Use the Soft limit and Hard limit controls to change the default limits. The
new limits apply to mods that already exist, except SongCore.

## API for mods

`include/watchdog/watchdog.h` has the C API. `include/watchdog/watchdog.hpp`
has a small C++ wrapper.

```cpp
#include "watchdog/watchdog.hpp"

Watchdog::Allocator heap("MyMod");
void* data = heap.alloc(1024);
heap.free(data);
```

- Register a mod name once with `watchdog_register_mod`. The same name returns
  the same handle.
- Use `watchdog_alloc`, `watchdog_calloc`, `watchdog_realloc` and
  `watchdog_free` with that handle.
- Use `watchdog_set_limits` to change the soft or hard limit. Pass 0 to keep
  the current value.
- Use `watchdog_get_stats` to read the counters for a mod.
- Use `watchdog_owner_of` to find which mod owns an address.
- Use `watchdog_api_version` to check the API version.

## Build and deploy

Requirements: CMake, Ninja, the Android NDK, `qpm`, and `adb`.

Build the mod:

```bash
cmake --build ./build && qpm qmod zip --skip_build
```

Copy the library to the Quest and start the game:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/copy.ps1
```

Options:

- `-SkipBuild` uses the current `build/libmemorywatchdog.so`.
- `-NoLaunch` copies the file and does not start the game.

The mod installs as `libmemorywatchdog.so` in
`/sdcard/ModData/com.beatgames.beatsaber/Modloader/mods/`.

## Logs and crash reports

All files are in `/sdcard/ModData/com.beatgames.beatsaber/logs2/MemoryWatchdog/`:

| File | Content |
| --- | --- |
| `events.log` | Mod registrations, denied allocations, suspect flags, redzone and free errors. |
| `crashes.log` | History of all crash reports. |
| `crash_<pid>.txt` | Full report of the last crash in that process. |

Events also go to logcat with the tag `MemoryWatchdog`.

To turn a crash report into file names and line numbers, use
`tools/symbolize_crash.py` with the NDK `llvm-symbolizer` and a debug build
of the mod:

```bash
python tools/symbolize_crash.py --pull --debug-dir build/debug
```

## Source layout

| Path | Content |
| --- | --- |
| `src/main.cpp` | Mod entry: setup, late load, menu button. |
| `src/heap.cpp` | Subheaps, allocator, redzones, quarantine, suspect detection. |
| `src/intercept.cpp` | GOT hooks, stack walk, late mod scan. |
| `src/api.cpp` | Exported C API. |
| `src/crash.cpp` | Crash handler and module table. |
| `src/monitor.cpp` | One-second monitor thread. |
| `src/ui.cpp` | BSML settings page. |
| `src/logfile.cpp` | Log file paths and writes. |

## License

MIT. See [LICENSE](LICENSE).
