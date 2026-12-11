# Brief: starting macOS guest support

This is a task brief for a coding agent picking up a new line of work in this repository.
Read `AGENTS.md` first; its rules apply here in full and are not repeated.

## What we are trying to do

iDroid runs the unmodified user space of an iPhone firmware on arm64 Android by having
`ikernel` stand in for XNU. The owner of this fork wants to find out whether the same
approach can run **macOS** (the Apple Silicon build), and to start the work.

The eventual goal is a macOS desktop session. That is far away and is **not** this task.
This task is the first, cheap part: get macOS command-line user space running under
`ikernel`, then see how far a headless `launchd` boot gets. Its real purpose is to replace
guesses with evidence about how much of `ikernel` carries over, before anyone commits to
the expensive part (the graphical session).

Nobody has tried this yet. Everything below about macOS is an assessment made from the
iDroid docs and general knowledge of macOS, not something that was run. Treat each macOS
claim as a hypothesis to check against the actual firmware, and say in your report which
ones held.

## Why it should be feasible

- Apple Silicon macOS and iOS are built from the same XNU tree. The trap mechanism
  (`svc #0x80`), BSD syscall numbers, Mach traps, Mach IPC and MIG, `kqueue`, and the
  pthread workqueue are shared. `kernel/gen/` was generated from `xnu-12377.1.9`.
- System binaries are `arm64e` in a dyld shared cache on both, with the same 16K page size.
- macOS's oldest supported chip is the M1, so the instruction-set floor should be no higher
  than this iPhone firmware's.
- A Mac restore image has the same broad shape as the iPhone one: AEA-wrapped APFS images
  for the System volume and cryptexes, plus device trees.

## What you need before you can run anything

Check these first. If one is missing, ask the owner for it rather than working around it.

1. **A macOS restore image (`UniversalMac_*.ipsw`) supplied by the owner.** Prefer the macOS
   release of the same generation as the iOS firmware in use (iOS 27.2.1, build `24B156`),
   so the XNU version, and therefore the trap and MIG tables, match `kernel/gen/`. Confirm
   the XNU version from the firmware instead of assuming it. It goes under the git-ignored
   `work/` and nothing from it is ever committed.
2. **Somewhere to run `ikernel`.** Either an arm64 Linux machine on kernel 5.13 or later
   (`IDROID_TARGET=local`, no phone needed, see `docs/development.md`) or an Android device
   or arm64 emulator over `adb`. Check `uname -m`: a cloud container is often x86_64 and
   cannot run `ikernel` at all.
3. **A Mac with Xcode** to build guest test programs against the macOS SDK. The NDK build of
   `ikernel` also normally happens on another machine and is copied over.

If you cannot run guest code, you can still do the parts that are testable without it (the
`fwprep` work has Go unit tests and runs on any host). Do those, and state plainly in your
report that nothing was executed under `ikernel`.

## Scope

In scope, in order:

1. **Reconnaissance, no code changes.** Use `build/host/fwprep ls` on the IPSW's images to
   establish the facts the rest depends on: which images hold the System volume and which
   cryptexes exist; where the shared cache lives; which device trees are included; where
   this macOS's `launchd` loads its jobs from; the XNU version.
2. **`fwprep` can prepare a macOS root.** Unpack the volumes and prepare the shared cache
   (rebase, thread-pointer rewrite, ISA rewrites).
3. **One macOS command-line binary runs to completion under `ikernel`.** Start with
   something trivial from the firmware (`/bin/echo`, `/bin/ls`), then `/bin/zsh -c`, then
   something that pulls in Foundation.
4. **The guest test suite builds for macOS and passes**, or you have a list of which tests
   fail and why.
5. **A headless `launchd` boot**: how far it gets, which daemons stay up, which crash-loop
   or hang, and what each of those is waiting for.

Out of scope for now. Do not start on these, and do not let them shape early design beyond
not blocking them:

- WindowServer, `loginwindow`, the Dock, Finder, or anything drawn on screen.
- The GPU stack (`gpu/`) and the Android app (`app/`).
- Intel apps. Rosetta needs kernel support and a CPU memory-ordering mode Android chips do
  not have; the x86_64 shared caches in the image can be ignored.
- DriverKit.

## Where the iPhone is hard-coded today

A survey of the tree found these. It is a starting map, not a complete list.

| Place | What is iOS- or iPhone-specific |
| --- | --- |
| `tools/fwprep/install.go:15-26` | The IPSW's size and the exact image names (`141-10327-223.dmg.aea`, the cryptex, `DeviceTree.d27ap.im4p`) are constants. A Mac image needs these chosen from its manifest, and likely has more than one cryptex. |
| `tools/fwprep/cache.go:56` (`codePatches`) | Absolute addresses in this one iPhone cache. Both patches concern Core Animation's renderer, so neither is needed for command-line work. They must not be applied to a macOS cache. |
| `tools/fwprep/registry.go:449` | The platform node is `D27AP` / `iPhone14,7`. |
| `tools/fwprep/data.go`, `launchd.go` | The iOS Data volume, SpringBoard preferences, and the lists of daemons to disable. All iOS-only; macOS needs its own, and only at step 5. |
| `kernel/bsd_sysctl.cpp` | Device and OS identity (`hw.machine`, `hw.model`, `hw.target`, `kern.osversion`, `kern.osproductversion`, and neighbours). |
| `kernel/bsd_proc.cpp:142` | `PROC_PIDPLATFORMINFO` always answers `PLATFORM_IOS`. |
| `kernel/loader.cpp`, `kernel/proc.cpp:277`, `kernel/bsd_fs.cpp:63` | The shared cache's guest path, `/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/`. macOS is believed to keep it under `System/Library/dyld/` instead: verify. |
| `kernel/iokit.cpp` | The iPhone panel, `D27AP` registry paths, services `backboardd` expects. |
| `scripts/build-guest.sh` and the other `build-*.sh` | `-sdk iphoneos`, `-miphoneos-version-min`. |
| `scripts/sym.sh`, `scripts/boot.sh`, `scripts/demo.sh` | Firmware paths under `work/` for this one build. |

## Design constraints

**iOS must keep working exactly as it does.** This fork tracks an upstream whose only
target is the iPhone firmware. Every change should be something upstream could take
without regressing iOS. If an iOS root is available, run `scripts/test-guest.sh` against it
before and after; if none is available, say so.

**Make the platform a property of the firmware root, decided once.** `AGENTS.md` is wary of
device-specific switches on product paths, for good reason: scattered `if (macos)` checks
rot. The shape that fits this codebase is for `fwprep` to record what it prepared (platform,
model, build, cache location) in the root, the way it already writes `registry.bin`, and
for `ikernel` to read that once at start and serve identity from it. That is a suggestion;
if you find a better shape, use it, but settle it before touching many files and explain
the choice in your report. The iPhone's current values should become the default data, not
a special case in code.

**Follow what XNU does, not what gets you further.** When a guest hits an unimplemented
call, read how XNU answers it (differences between the two systems are mostly under
`XNU_TARGET_OS_OSX` and `CONFIG_*` conditionals in the sources under `work/src/`), then
write clean-room code. Do not make a call return success just to get past it: a daemon that
believes a lie fails later in a way that is much harder to trace. If a stub really is the
right answer for now, the code says what it stands in for.

**Keep `fwprep` the single place firmware is prepared**, for macOS as for iOS.

## Choices that are yours to make, with what is known

- **Which Mac to describe.** The image carries device trees for every supported Mac. The
  identity and registry should come from one of them. The fewer devices a model has, the
  fewer daemons will sit waiting for missing hardware. The virtual Mac model that Apple's
  own virtualization uses (believed to ship in the same image as `vma2macosap`) is worth a
  look first: macOS already expects to run on it with almost no real hardware. Verify it is
  there and say which model you chose and why.
- **How to find the unimplemented surface.** `--log missing` lists calls `ikernel` does not
  implement; `--log trap --only NAME` with `--guest-env OS_ACTIVITY_DT_MODE=1` shows one
  program's calls and its `os_log` output. `docs/development.md` has the rest, including
  how to get guest backtraces and symbolize them.
- **macOS variants of the tests.** Most of `tests/guest/` is plain C or Foundation and
  should build for macOS with a different SDK and deployment-target flag. Some are about
  iOS-only things (the Metal tests, `persona`, `hidblob`); leave those out with a reason
  rather than bending them.

## Things believed true that you should check, not trust

- The shared cache's location on macOS and whether it is split into the same kind of
  subcache files `cache.go` already handles.
- Whether this macOS's `launchd` reads job plists from `LaunchDaemons` directories or, like
  the iPhone firmware, only from a prebuilt cache at `/System/Library/xpc/launchd.plist`.
- Whether the slide and pointer formats in the macOS cache are the ones `cache.go`
  implements (`applySlideV5`).
- Whether the commpage `ikernel` builds matches what macOS's `libsystem` reads.
- Later, and only as a note for whoever continues: whether WindowServer can composite
  without Metal. The working assumption is that it cannot, which would make the GPU path
  mandatory for a desktop.

## What to hand back

Work on a branch, in small signed-off commits, and do not open a pull request unless asked.
When you stop, report:

- How far down the scope list you got, with the command and log lines that show it. Only
  call a step done if you ran it and saw it work.
- The reconnaissance facts from step 1.
- Each "believed true" item above: confirmed, wrong (and what is true instead), or not
  reached.
- The calls and services macOS user space needed that `ikernel` lacked, split into ones you
  implemented and ones still missing.
- For a `launchd` boot, the daemons that did not stay up and what each was waiting for.
- Anything you could not test and why.
- Your read on the next step and its size, especially anything that changes the estimate
  of the graphical session.
